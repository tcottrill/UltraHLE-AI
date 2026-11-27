// Optional Windows x64 VR4300 block recompiler. No guest RAM markers, no
// serialized host pointers, and no alternate implementation of guest faults.
#include <asmjit/x86.h>
#include <cstddef>
#include <cstring>
#include <cstdlib>
#include "ultra.h"
#include "cpujit.h"
#include "opdefs.h"

#if defined(UHLE_X64_JIT) && defined(_WIN64)
using namespace asmjit;
using x86::Assembler;
using x86::Gp;
using x86::rax; using x86::eax; using x86::al;
using x86::rbx; using x86::rcx; using x86::ecx; using x86::cl;
using x86::edx; using x86::dl; using x86::r8d; using x86::rsp;
using x86::r8b; using x86::r9; using x86::r9d; using x86::r10;
using x86::xmm0; using x86::xmm1;
using x86::rdx; using x86::r10d; using x86::r10w; using x86::r10b;
using x86::qword_ptr; using x86::dword_ptr; using x86::word_ptr; using x86::byte_ptr;

qword cpu_jit_native_ops, cpu_jit_fallback_ops;
qword cpu_jit_branches, cpu_jit_memory_ops;
qword cpu_jit_chains;
qword cpu_jit_inblock_ops;
qword cpu_jit_direct_sites; // loads and stores compiled as direct RAM access
qword cpu_jit_fp_sites;     // FPU instructions compiled natively

namespace {
using BlockFn = void (*)(State *);
// Two blocks per set: a routine and one that shares its hash (or a block and
// the delay-slot block of another address) no longer evict each other on
// every call. The old direct-mapped XOR index rebuilt 3 million blocks in
// 1.2 billion instructions of Conker's Bad Fur Day.
constexpr unsigned kSets=65536, kEntries=kSets*2;
unsigned char recent[kSets];
// One exit of an LLE block to a constant PC. The dispatcher fills it in the
// first time that exit is followed by a usable block; from then on the exit
// jumps straight to that block while everything the dispatcher would check
// still holds (emit_link).
struct Link {
    BlockFn fn;             // the target's entry after its prologue; null: not linked
    const qword *genp;      // the target line's I-cache generation ...
    qword gen;              // ... and its value when linked
    const qword *serialp;   // the target block's serial (changes when replaced)
    qword serial;
    dword status, tlb;      // Status and TLB generation when linked
    int count;              // the target's instruction budget
    dword target;           // the PC this exit leaves at
};
constexpr int kLinks=6;
struct Block {
    BlockFn fn=nullptr;
    BlockFn entry=nullptr;  // chain entry (LLE blocks outside a delay slot)
    Link *links=nullptr;
    qword serial=0;
    dword pc=1, status=0, tlb=0;
    int lle=0, slot=0, count=0;
    qword generation=0;
    dword words[8]{};
};
JitRuntime runtime;
Block blocks[kEntries];
bool selected=false, failed=false;
bool running=false, clear_pending=false;
qword compiled=0, replaced=0, changed=0, serials=0;
Link *pending_link; // the exit the last block left by, when it could not chain
void drop(Block& b) {
    if(b.fn) runtime.release(b.fn);
    delete[] b.links;
    b=Block{};
    pending_link=nullptr;
}

struct EmitError : ErrorHandler {
    Error error=Error::kOk;
    void handle_error(Error e,const char *,BaseEmitter *) override { error=e; }
};

x86::Mem regmem(int r) { return qword_ptr(rbx,int(offsetof(State,g)+r*sizeof(qreg))); }
x86::Mem field32(size_t offset) { return dword_ptr(rbx,int(offset)); }
x86::Mem field64(size_t offset) { return qword_ptr(rbx,int(offset)); }
void readreg(Assembler& a,Gp out,int r) {
    if(r) a.mov(out,regmem(r)); else a.xor_(out.r32(),out.r32());
}
void writereg(Assembler& a,int r,Gp value) { if(r) a.mov(regmem(r),value); }
template<class Fn> void call(Assembler& a,Fn fn) { a.call(imm(reinterpret_cast<uintptr_t>(fn))); }
void advance(Assembler& a,int n) {
    if(n) { a.mov(ecx,n); call(a,cpu_jit_advance); }
}

// All supported arithmetic is nontrapping. 32-bit results sign extend;
// SRA/SRAV intentionally shift the VR4300's full 64-bit source first.
bool alu(Assembler& a,dword word) {
    int op=OP_OP(word), f=OP_FUNC(word), rs=OP_RS(word), rt=OP_RT(word), rd=OP_RD(word);
    int sa=OP_SHAMT(word), simm=(short)word, uimm=word&65535;
    bool narrow=false;
    if(op==SPECIAL) {
        switch(f) {
        case SLL: case SRL: case SRA:
            readreg(a,rax,rt);
            if(f==SLL) a.shl(eax,sa);
            else if(f==SRL) a.shr(eax,sa); else a.sar(rax,sa);
            narrow=true; break;
        case SLLV: case SRLV: case SRAV:
            readreg(a,rax,rt); readreg(a,rcx,rs); a.and_(ecx,31);
            if(f==SLLV) a.shl(eax,cl);
            else if(f==SRLV) a.shr(eax,cl); else a.sar(rax,cl);
            narrow=true; break;
        case DSLLV: case DSRLV: case DSRAV:
            readreg(a,rax,rt); readreg(a,rcx,rs);
            if(f==DSLLV) a.shl(rax,cl);
            else if(f==DSRLV) a.shr(rax,cl); else a.sar(rax,cl);
            break;
        case DSLL: case DSRL: case DSRA: case DSLL32: case DSRL32: case DSRA32:
            readreg(a,rax,rt);
            if(f&4) sa+=32;
            if((f&3)==0) a.shl(rax,sa);
            else if((f&3)==2) a.shr(rax,sa); else a.sar(rax,sa);
            break;
        case ADDU: case SUBU: case DADDU: case DSUBU:
        case AND: case OR: case XOR: case NOR: case SLT: case SLTU:
            readreg(a,rax,rs); readreg(a,rcx,rt);
            switch(f) {
            case ADDU: a.add(eax,ecx); narrow=true; break;
            case SUBU: a.sub(eax,ecx); narrow=true; break;
            case DADDU: a.add(rax,rcx); break;
            case DSUBU: a.sub(rax,rcx); break;
            case AND: a.and_(rax,rcx); break;
            case OR: a.or_(rax,rcx); break;
            case XOR: a.xor_(rax,rcx); break;
            case NOR: a.or_(rax,rcx); a.not_(rax); break;
            default:
                a.cmp(rax,rcx);
                if(f==SLT) a.setl(al); else a.setb(al);
                a.movzx(eax,al); break;
            }
            break;
        case MFHI: a.mov(rax,field64(offsetof(State,mhi))); break;
        case MFLO: a.mov(rax,field64(offsetof(State,mlo))); break;
        case MTHI: case MTLO:
            readreg(a,rax,rs);
            a.mov(field64(f==MTHI?offsetof(State,mhi):offsetof(State,mlo)),rax);
            return true;
        default: return false;
        }
    } else {
        rd=rt;
        switch(op) {
        case ADDIU: readreg(a,rax,rs); a.add(eax,simm); narrow=true; break;
        case DADDIU: readreg(a,rax,rs); a.add(rax,simm); break;
        case SLTI: case SLTIU:
            readreg(a,rax,rs); a.cmp(rax,simm);
            if(op==SLTI) a.setl(al); else a.setb(al);
            a.movzx(eax,al); break;
        case ANDI: readreg(a,rax,rs); a.and_(eax,uimm); break;
        case ORI: readreg(a,rax,rs); a.or_(rax,uimm); break;
        case XORI: readreg(a,rax,rs); a.xor_(rax,uimm); break;
        case LUI:
            if((uimm&0x1f00)==0x0400) return false; // memiodetected side effect
            a.mov(rax,int64_t(int32_t(uint32_t(uimm)<<16))); break;
        default: return false;
        }
    }
    if(narrow) a.movsxd(rax,eax);
    writereg(a,rd,rax);
    return true;
}

int branch_kind(dword w) {
    int op=OP_OP(w),f=OP_FUNC(w),rt=OP_RT(w);
    if(op==J || op==JAL) return 4|(op==JAL?2:0);
    if(op==SPECIAL && (f==JR || f==JALR)) return 12|(f==JALR?2:0);
    if(op>=BEQ && op<=BGTZ) return 0;
    if(op>=BEQL && op<=BGTZL) return 1;
    if(op==REGIMM && (rt<=3 || (rt>=16 && rt<=19))) return ((rt&2)?1:0)|((rt&16)?2:0);
    return -1;
}
void branch(Assembler& a,dword w,int kind) {
    int op=OP_OP(w);
    if(!(kind&4)) {
        readreg(a,rax,OP_RS(w));
        if(op==REGIMM) {
            a.test(rax,rax);
            if(OP_RT(w)&1) a.setge(dl); else a.setl(dl);
        } else if((op&15)==BEQ || (op&15)==BNE) {
            readreg(a,rcx,OP_RT(w)); a.cmp(rax,rcx);
            if((op&15)==BEQ) a.sete(dl); else a.setne(dl);
        } else {
            a.test(rax,rax);
            if((op&15)==BLEZ) a.setle(dl); else a.setg(dl);
        }
        a.movzx(edx,dl);
    } else a.mov(edx,1);
    a.mov(ecx,w); a.mov(r8d,kind); call(a,cpu_jit_branch);
}
int memory_bytes(dword w,bool& write) {
    write=false;
    switch(OP_OP(w)) {
    case LB: return -1; case LBU: return 1;
    case LH: return -2; case LHU: return 2;
    case LW: return 4; case LD: return 8;
    case SB: write=true; return 1; case SH: write=true; return 2;
    case SW: write=true; return 4; case SD: write=true; return 8;
    default: return 0;
    }
}

// ---- LLE blocks that keep the pipeline in generated code ----------------
// Inside such a block the PC is a compile-time constant (dispatch requires a
// 32-bit PC, no pending delay slot, kernel mode), so the state the
// interpreter's c_pipeline_begin/c_pipeline_end_lle would leave after each
// instruction is written as constants, once, where the block can exit.
CpuJitStatics hs;
int hs_state; // 0 unknown, 1 usable, -1 a variable is out of disp32 reach
bool reach(const void *p) { intptr_t d=intptr_t(p)-intptr_t(&st); return d==int32_t(d); }
bool statics_ready() {
    if(!hs_state) {
        cpu_jit_statics(&hs);
        hs_state=(reach(hs.icount) && reach(hs.next64) && reach(hs.brto64) && reach(hs.pcnext) &&
                  reach(hs.brto) && reach(hs.bthi) && reach(hs.br) && reach(hs.bt64) &&
                  reach(&cpu_pc64) && reach(&cpu_pchi) && reach(&cpu_jit_native_ops) &&
                  reach(&cpu_jit_branches) && reach(&lle_tlbgen) && reach(&cpu_jit_chains))?1:-1;
    }
    return hs_state>0;
}
x86::Mem g32(const void *p) { return dword_ptr(rbx,int32_t(intptr_t(p)-intptr_t(&st))); }
x86::Mem g64(const void *p) { return qword_ptr(rbx,int32_t(intptr_t(p)-intptr_t(&st))); }
int32_t hi32(dword v) { return int32_t(v)>>31; } // high word of a sign-extended PC

void sync_counts(Assembler& a,int n) {
    a.add(g64(hs.icount),n);
    a.sub(field32(offsetof(State,bailout)),n);
    a.add(g64(&cpu_jit_native_ops),n);
}
// n straight-line instructions done; the next one is at 32-bit PC `next`.
void sync_linear(Assembler& a,int n,dword next) {
    if(!n) return;
    sync_counts(a,n);
    a.mov(field32(offsetof(State,pc)),int32_t(next));
    a.mov(g64(hs.next64),int32_t(next)); // sign-extends
    a.mov(g32(hs.pcnext),int32_t(next));
    a.mov(g32(hs.br),0);
    a.mov(g32(&cpu_pchi),hi32(next));
}
// Leave the block at L->target: into the linked block if it is still the
// one the dispatcher would run, else back to the dispatcher, which links.
// The state is complete (sync_*) when this runs.
void emit_link(Assembler& a,Link *L,const Label& done) {
    Label fail=a.new_label();
    a.mov(r10,imm(reinterpret_cast<uintptr_t>(L)));
    a.mov(rax,qword_ptr(r10,int(offsetof(Link,fn)))); a.test(rax,rax); a.jz(fail);
    a.mov(rcx,qword_ptr(r10,int(offsetof(Link,genp)))); a.mov(rcx,qword_ptr(rcx));
    a.cmp(rcx,qword_ptr(r10,int(offsetof(Link,gen)))); a.jne(fail);
    a.mov(rcx,qword_ptr(r10,int(offsetof(Link,serialp)))); a.mov(rcx,qword_ptr(rcx));
    a.cmp(rcx,qword_ptr(r10,int(offsetof(Link,serial)))); a.jne(fail);
    a.mov(ecx,field32(offsetof(State,mmu)+12*sizeof(qreg)));
    a.cmp(ecx,dword_ptr(r10,int(offsetof(Link,status)))); a.jne(fail);
    a.mov(ecx,g32(&lle_tlbgen));
    a.cmp(ecx,dword_ptr(r10,int(offsetof(Link,tlb)))); a.jne(fail);
    a.mov(ecx,field32(offsetof(State,bailout)));
    a.cmp(ecx,dword_ptr(r10,int(offsetof(Link,count)))); a.jl(fail);
    a.add(g64(&cpu_jit_chains),1);
    a.jmp(rax);
    a.bind(fail);
    a.mov(rax,imm(reinterpret_cast<uintptr_t>(&pending_link)));
    a.mov(qword_ptr(rax),r10);
    a.jmp(done);
}
// ---- direct RDRAM loads and stores --------------------------------------
// With the D-cache model off (cpucache.c cache_dmodel) the interpreter's
// fast path, op_k0addr, is a plain memory access: a sign-extended 32-bit
// address in KSEG0, inside RDRAM, aligned. Generated code makes the same
// tests and reads or writes the host's copy itself; anything else (mapped
// data, KSEG1, hardware, a fault) takes cpu_jit_memory as before.
// RDRAM is host-order 32-bit words: guest byte a is host byte a^3, a
// halfword is at a^2, a doubleword is its high word first.
byte *ram_host;   // host address of guest 0x80000000
dword ram_bytes;
int ram_state;    // 0 unknown, 1 usable, -1 KSEG0's RDRAM pages aren't one plain block
bool ram_ready() {
    if(!ram_state) {
        ram_state=-1;
        const dword pages=dword(mem.ramsize)>>12;
        if(pages && !(mem.ramsize&0xfff) && mem.ramsize<=0x10000000 && statics_ready() &&
           reach(hs.physnone) && reach(hs.sidefx)) {
            byte *bias=mem.lookupr[0x80000];
            bool same=true;
            for(dword i=0;i<pages && same;i++)
                same=mem.lookupr[0x80000+i]==bias && mem.lookupw[0x80000+i]==bias;
            if(same) { ram_host=bias+0x80000000u; ram_bytes=dword(mem.ramsize); ram_state=1; }
        }
    }
    return ram_state>0;
}
// `before` straight-line instructions are uncounted and stay so on the fast
// path, where this one joins them. The slow path brings the state up to
// date, calls the helper, leaves the block if it faulted or was cut short,
// and otherwise takes the counts back by before+1: the caller's next sync
// then counts them once and rewrites the PC fields.
void direct_memory(Assembler& a,dword w,int bytes,bool write,int before,dword pc,const Label& done) {
    const int rs=OP_RS(w), rt=OP_RT(w), size=bytes<0?-bytes:bytes;
    const int32_t off=int32_t(int16_t(w));
    Label slow=a.new_label(), join=a.new_label();
    readreg(a,rax,rs);
    if(off) a.add(rax,off);
    a.movsxd(rcx,eax); a.cmp(rcx,rax); a.jne(slow);       // a sign-extended 32-bit address
    a.mov(ecx,eax); a.add(ecx,int32_t(0x80000000u));      // offset into RDRAM if KSEG0
    a.cmp(ecx,int32_t(ram_bytes)); a.jae(slow);           // (unsigned: also rejects other segments)
    if(size>1) { a.test(al,size-1); a.jnz(slow); }
    a.mov(rdx,imm(reinterpret_cast<uintptr_t>(ram_host)));
    if(!write) {
        switch(bytes) {
        case -1: a.xor_(ecx,3); a.movsx(rax,byte_ptr(rdx,rcx)); break;
        case  1: a.xor_(ecx,3); a.movzx(eax,byte_ptr(rdx,rcx)); break;
        case -2: a.xor_(ecx,2); a.movsx(rax,word_ptr(rdx,rcx)); break;
        case  2: a.xor_(ecx,2); a.movzx(eax,word_ptr(rdx,rcx)); break;
        case  4: a.movsxd(rax,dword_ptr(rdx,rcx)); break;
        default: a.mov(r10d,dword_ptr(rdx,rcx)); a.mov(eax,dword_ptr(rdx,rcx,0,4));
                 a.shl(r10,32); a.or_(rax,r10); break;
        }
        writereg(a,rt,rax);
    } else {
        readreg(a,r10,rt);
        switch(bytes) {
        case 1: a.xor_(ecx,3); a.mov(byte_ptr(rdx,rcx),r10b); break;
        case 2: a.xor_(ecx,2); a.mov(word_ptr(rdx,rcx),r10w); break;
        case 4: a.mov(dword_ptr(rdx,rcx),r10d); break;
        default: a.mov(dword_ptr(rdx,rcx,0,4),r10d); a.shr(r10,32);
                 a.mov(dword_ptr(rdx,rcx),r10d); break;
        }
        a.add(g64(hs.sidefx),1);
    }
    a.mov(g32(hs.physnone),0);
    a.jmp(join);
    a.bind(slow);
    sync_linear(a,before,pc);
    a.mov(ecx,w); a.mov(edx,bytes); a.mov(r8d,write?1:0);
    call(a,cpu_jit_memory);
    a.cmp(field32(offsetof(State,pc)),pc+4); a.jne(done);
    a.cmp(field32(offsetof(State,bailout)),0); a.jle(done);
    sync_counts(a,-(before+1));
    a.bind(join);
    cpu_jit_direct_sites++;
}
// ---- native floating point (LLE fast blocks) ----------------------------
// The interpreter's LLE FPU (cpuc.c op_fpu_lleop, after ares) computes on
// the host and turns the host's exception flags into FCSR causes. The
// common case does the same here without leaving generated code: operands
// that are numbers, zeros or infinities, round to nearest, and a result
// that raised nothing but "inexact" with that trap disabled. Anything else
// (a NaN or denormal operand or result, another flag, another rounding
// mode, an enabled trap, the other Status.FR layout) has changed no state
// yet and runs the instruction through cpu_jit_op.
// Registers (cpuc.c fpr_phys): FR=1 keeps register r in st.f[r] (low) and
// fpr_hi[r]; FR=0 an even r in st.f[r], st.f[r+1] and an odd one in
// fpr_hi[r-1], fpr_hi[r]. The layout is fixed when the block is compiled
// and tested when it runs.
x86::Mem fp_f(int r) { return field32(offsetof(State,f)+size_t(r&31)*sizeof(freg)); }
x86::Mem fp_lo(int r,bool fr1) { r&=31; return (fr1 || !(r&1))?fp_f(r):g32(hs.fprhi+(r-1)); }
x86::Mem fp_hi(int r,bool fr1) { r&=31; return (!fr1 && !(r&1))?fp_f(r+1):g32(hs.fprhi+r); }
x86::Mem fp_status() { return field32(offsetof(State,mmu)+12*sizeof(qreg)); }
// the slow half shared by every site: see direct_memory
void fp_slow(Assembler& a,dword w,int before,dword pc,const Label& done) {
    sync_linear(a,before,pc);
    a.mov(ecx,w); call(a,cpu_jit_op);
    a.cmp(field32(offsetof(State,pc)),pc+4); a.jne(done);
    a.cmp(field32(offsetof(State,bailout)),0); a.jle(done);
    sync_counts(a,-(before+1));
}
// false: not one of them, nothing emitted
bool native_fp(Assembler& a,dword w,int before,dword pc,const Label& done,bool& store) {
    const int op=OP_OP(w);
    const bool fr1=(st.mmu[12].d&0x04000000u)!=0;
    const bool mem=op==LWC1 || op==LDC1 || op==SWC1 || op==SDC1;
    if(!mem && op!=COP1) return false;
    if(!reach(hs.fprhi) || !reach(hs.fprhi+31)) return false;
    if(mem && (cache_dmodel || !ram_ready())) return false;
    if(!mem) {
        const int fmt=OP_RS(w), fn=OP_FUNC(w);
        if(fmt!=0 && fmt!=4 && fmt!=16 && fmt!=17) return false;
        if((fmt==16 || fmt==17) && !(fn<=3 || fn==6 || fn>=48)) return false;
    }
    Label slow=a.new_label(), join=a.new_label();
    // Status.CU1 set (else coprocessor unusable, lle_cop1unusable), and for
    // the instructions that depend on it, the FR layout this was compiled for.
    // LWC1, SWC1, MFC1 and MTC1 use st.f[r] in either layout.
    const bool any_layout=op==LWC1 || op==SWC1 || (op==COP1 && (OP_RS(w)==0 || OP_RS(w)==4));
    auto guard=[&]() {
        if(any_layout) { a.test(fp_status(),int32_t(0x20000000)); a.jz(slow); return; }
        a.mov(eax,fp_status()); a.and_(eax,int32_t(0x24000000));
        a.cmp(eax,int32_t(0x20000000|(fr1?0x04000000:0))); a.jne(slow);
    };
    if(mem) {
        const int rs=OP_RS(w), rt=OP_RT(w);
        const bool wide=op==LDC1 || op==SDC1;
        const int32_t off=int32_t(int16_t(w));
        const int r64=fr1?rt:(rt&30); // fpr_get64/fpr_set64
        guard();
        readreg(a,rax,rs);
        if(off) a.add(rax,off);
        a.movsxd(rcx,eax); a.cmp(rcx,rax); a.jne(slow);
        a.mov(ecx,eax); a.add(ecx,int32_t(0x80000000u));
        a.cmp(ecx,int32_t(ram_bytes)); a.jae(slow);
        a.test(al,wide?7:3); a.jnz(slow);
        a.mov(rdx,imm(reinterpret_cast<uintptr_t>(ram_host)));
        switch(op) {
        case LWC1:
            a.mov(eax,dword_ptr(rdx,rcx)); a.mov(fp_f(rt),eax);
            a.add(g64(hs.sidefx),1);
            break;
        case LDC1: // the high word first
            a.mov(eax,dword_ptr(rdx,rcx)); a.mov(r10d,dword_ptr(rdx,rcx,0,4));
            a.mov(fp_f(r64),r10d);
            a.mov(fr1?g32(hs.fprhi+r64):fp_f(r64+1),eax);
            a.add(g64(hs.sidefx),1);
            break;
        case SWC1:
            a.mov(eax,fp_f(rt)); a.mov(dword_ptr(rdx,rcx),eax);
            a.add(g64(hs.sidefx),1);
            store=true;
            break;
        default: // SDC1
            a.mov(eax,fr1?g32(hs.fprhi+r64):fp_f(r64+1)); a.mov(r10d,fp_f(r64));
            a.mov(dword_ptr(rdx,rcx),eax); a.mov(dword_ptr(rdx,rcx,0,4),r10d);
            a.add(g64(hs.sidefx),1);
            store=true;
            break;
        }
        a.mov(g32(hs.physnone),0);
    } else {
        const int fmt=OP_RS(w), fn=OP_FUNC(w), ft=OP_RT(w), fsr=OP_RD(w), fd=OP_SHAMT(w);
        guard();
        const bool single=fmt==16;
        const int fs=fr1?fsr:(fsr&30); // fpu_fs
        const x86::Mem fcr=field32(offsetof(State,fcr31));
        const x86::Mem tmp=dword_ptr(rsp,0); // shadow space, free between calls
        auto load=[&](const x86::Vec& x,int r) {
            if(single) a.movd(x,fp_lo(r,fr1));
            else {
                a.mov(eax,fp_lo(r,fr1)); a.mov(ecx,fp_hi(r,fr1));
                a.shl(rcx,32); a.or_(rax,rcx); a.movq(x,rax);
            }
        };
        if(fmt==0) { // MFC1: the low word of st.f[fs], sign-extended
            if(ft) { a.movsxd(rax,fp_f(fsr)); writereg(a,ft,rax); }
        } else if(fmt==4) { // MTC1
            readreg(a,rax,ft); a.mov(fp_f(fsr),eax);
        } else if(fn<=3) { // ADD SUB MUL DIV
            a.test(fcr,3); a.jnz(slow);                 // round to nearest only
            load(xmm0,fs); load(xmm1,ft);
            { // host_clearexc: ldmxcsr is slow, so only when a flag is set
                Label clear=a.new_label();
                a.stmxcsr(tmp); a.test(tmp,0x3f); a.jz(clear);
                a.and_(tmp,int32_t(~0x3f)); a.ldmxcsr(tmp);
                a.bind(clear);
            }
            if(single) switch(fn) {
                case 0: a.addss(xmm0,xmm1); break; case 1: a.subss(xmm0,xmm1); break;
                case 2: a.mulss(xmm0,xmm1); break; default: a.divss(xmm0,xmm1); break;
            } else switch(fn) {
                case 0: a.addsd(xmm0,xmm1); break; case 1: a.subsd(xmm0,xmm1); break;
                case 2: a.mulsd(xmm0,xmm1); break; default: a.divsd(xmm0,xmm1); break;
            }
            a.stmxcsr(tmp); a.mov(edx,tmp);
            a.test(edx,0x1f); a.jnz(slow);              // invalid, denormal operand, /0, overflow, underflow
            if(single) a.ucomiss(xmm0,xmm0); else a.ucomisd(xmm0,xmm0);
            a.jp(slow);                                 // a NaN (a quiet NaN operand raises nothing)
            // a denormal result that is exact raises no host flag: exponent 0, mantissa not
            {
                Label notden=a.new_label();
                if(single) {
                    a.movd(eax,xmm0);
                    a.test(eax,int32_t(0x7f800000)); a.jnz(notden);
                    a.test(eax,int32_t(0x007fffff)); a.jnz(slow);
                } else {
                    a.movq(rax,xmm0); a.shl(rax,1);     // the sign out
                    a.mov(rcx,rax); a.shr(rcx,53); a.jnz(notden);
                    a.test(rax,rax); a.jnz(slow);
                }
                a.bind(notden);
            }
            Label exact=a.new_label();
            a.mov(ecx,fcr); a.and_(ecx,int32_t(~0x0003f000));
            a.test(edx,0x20); a.jz(exact);
            a.test(ecx,0x80); a.jnz(slow);              // the inexact trap is enabled
            a.or_(ecx,0x1004);                          // cause and flag I
            a.bind(exact);
            a.mov(fcr,ecx);
            if(single) { a.movd(fp_lo(fd,fr1),xmm0); a.mov(fp_hi(fd,fr1),0); }
            else {
                a.movq(rax,xmm0); a.mov(fp_lo(fd,fr1),eax);
                a.shr(rax,32); a.mov(fp_hi(fd,fr1),eax);
            }
        } else if(fn==6) { // MOV: all 64 bits, no causes
            a.mov(eax,fp_lo(fs,fr1)); a.mov(ecx,fp_hi(fs,fr1));
            a.mov(fp_lo(fd,fr1),eax); a.mov(fp_hi(fd,fr1),ecx);
        } else if(fn>=48) { // C.cond: bit 1 equal, bit 2 less; unordered goes the slow way
            load(xmm0,fs); load(xmm1,ft);
            if(single) a.ucomiss(xmm0,xmm1); else a.ucomisd(xmm0,xmm1);
            a.jp(slow);
            switch(fn&6) {
            case 0: a.mov(eax,0); break;
            case 2: a.sete(al); a.movzx(eax,al); break;
            case 4: a.setb(al); a.movzx(eax,al); break;
            default: a.setbe(al); a.movzx(eax,al); break;
            }
            a.and_(fcr,int32_t(~0x0003f000));
            a.mov(field32(offsetof(State,fputrue)),eax);
        }
    }
    a.jmp(join);
    a.bind(slow);
    fp_slow(a,w,before,pc,done);
    a.bind(join);
    cpu_jit_fp_sites++;
    return true;
}
bool alu_ok(dword w) {
    CodeHolder scratch;
    if(scratch.init(runtime.environment())!=Error::kOk) return false;
    Assembler t(&scratch);
    return alu(t,w);
}
// A branch or jump at `pc` and its delay slot `slot` (a nontrapping integer
// instruction), both native. `before` straight-line instructions are still
// uncounted. Taken: state at the target, then the link L (a constant target
// other than the block's own start) or `tail`. Not taken: state at pc+8 and
// the caller goes on compiling there. 0: not representable, nothing
// emitted; 1: done; 2: done and L used.
int native_branch(Assembler& a,dword w,int kind,dword pc,dword slot,int before,
                  const Label& tail,const Label& done,dword blockpc,Link *L) {
    const int op=OP_OP(w), rs=OP_RS(w);
    const bool jump=(kind&4)!=0, reg=(kind&8)!=0, link=(kind&2)!=0, likely=!jump && (kind&1);
    const int64_t next64=int64_t(int32_t(pc+4));
    const dword fall=pc+8;
    int64_t t64=0;
    if(!jump) {
        t64=next64+(int64_t(int16_t(w))<<2);
        if(t64!=int64_t(int32_t(t64))) return 0;
    } else if(!reg) t64=(next64&~int64_t(0x0fffffff))|int64_t((w&0x03ffffffu)<<2);
    const dword t32=dword(t64);
    Label skip=a.new_label(), nottaken=a.new_label();
    // Condition and jump register are read before the link and the slot.
    if(!jump) {
        readreg(a,rax,rs);
        if(op==REGIMM) {
            a.test(rax,rax);
            if(OP_RT(w)&1) a.setge(r8b); else a.setl(r8b);
        } else if((op&15)==BEQ || (op&15)==BNE) {
            readreg(a,rcx,OP_RT(w)); a.cmp(rax,rcx);
            if((op&15)==BEQ) a.sete(r8b); else a.setne(r8b);
        } else {
            a.test(rax,rax);
            if((op&15)==BLEZ) a.setle(r8b); else a.setg(r8b);
        }
    } else if(reg) readreg(a,r9,rs);
    if(link) {
        int lr=reg?OP_RD(w):31;
        if(lr) { a.mov(rax,next64+4); writereg(a,lr,rax); }
    }
    if(likely) { a.test(r8b,r8b); a.jz(skip); }
    alu(a,slot); // uses rax/rcx only
    if(!jump && !likely) { a.test(r8b,r8b); a.jz(nottaken); }
    // Taken, delay slot done.
    sync_counts(a,before+2);
    a.add(g64(&cpu_jit_branches),1);
    a.mov(g32(hs.br),0);
    if(!reg) {
        a.mov(field32(offsetof(State,pc)),int32_t(t32));
        a.mov(g64(hs.next64),int32_t(t32));
        a.mov(g32(hs.pcnext),int32_t(t32));
        a.mov(g32(hs.brto),int32_t(t32));
        a.mov(g64(hs.brto64),int32_t(t32));
        a.mov(g32(hs.bt64),0);
        a.mov(g32(hs.bthi),hi32(t32));
        a.mov(g32(&cpu_pchi),hi32(t32));
        a.mov(field32(offsetof(State,branchto)),int32_t(t32));
        a.mov(field32(offsetof(State,branchtype)),link?BRANCH_CALL:BRANCH_NORMAL);
    } else {
        // The register may hold a PC outside the sign-extended 32-bit space.
        a.movsxd(rax,r9d); a.xor_(ecx,ecx); a.cmp(rax,r9); a.setne(cl);
        a.mov(rax,r9); a.shr(rax,32);
        a.mov(field32(offsetof(State,pc)),r9d);
        a.mov(g64(hs.next64),r9);
        a.mov(g32(hs.pcnext),r9d);
        a.mov(g32(hs.brto),r9d);
        a.mov(g64(hs.brto64),r9);
        a.mov(g32(hs.bt64),ecx);
        a.mov(g32(&cpu_pc64),ecx);
        a.mov(g32(hs.bthi),eax);
        a.mov(g32(&cpu_pchi),eax);
        a.mov(field32(offsetof(State,branchto)),r9d);
        a.mov(field32(offsetof(State,branchtype)),link?BRANCH_CALL:rs==31?BRANCH_RET:BRANCH_NORMAL);
        if(!link && rs==31) { // c_pipeline_end_lle's hook after a return
            Label none=a.new_label();
            a.cmp(r9d,int32_t(fall)); a.je(none);
            a.cmp(field32(offsetof(State,memiodetected)),0); a.je(none);
            call(a,cpu_jit_memio);
            a.bind(none);
        }
    }
    // The idle loop: count the rest of the burst instead of running it.
    if(!reg && t32==pc && slot==0) call(a,cpu_jit_idle);
    const bool chained=!reg && L && t32!=blockpc;
    if(chained) { L->target=t32; emit_link(a,L,done); }
    if(jump) return chained?2:1; // a register jump goes on into `tail`
    if(!chained) a.jmp(tail);
    if(likely) { // not taken: the slot is skipped, the branch alone ran
        a.bind(skip);
        sync_counts(a,before+1);
        a.add(g64(&cpu_jit_branches),1);
        a.mov(field32(offsetof(State,pc)),int32_t(fall));
        a.mov(g64(hs.next64),int32_t(pc+4));
        a.mov(g32(hs.pcnext),int32_t(pc+4));
        a.mov(g32(hs.br),3);
        a.mov(g32(&cpu_pchi),hi32(fall));
    } else { // not taken: branch and slot ran, BD state as the interpreter leaves it
        a.bind(nottaken);
        sync_counts(a,before+2);
        a.add(g64(&cpu_jit_branches),1);
        a.mov(field32(offsetof(State,pc)),int32_t(fall));
        a.mov(g64(hs.next64),int32_t(fall));
        a.mov(g32(hs.pcnext),int32_t(fall));
        a.mov(g32(hs.br),0);
        a.mov(g32(hs.bt64),0);
        a.mov(g32(hs.bthi),int32_t(dword(uint64_t(next64+4)>>32)));
        a.mov(g32(&cpu_pchi),hi32(fall));
        a.mov(field32(offsetof(State,branchto)),int32_t(fall));
    }
    return chained?2:1;
}

// Instructions run inside a block by the interpreter's own code
// (cpu_jit_op). None of them can change what the block was compiled from or
// leave a delay slot pending: no branches, COP0, CACHE, ERET or patches.
// An exception shows as a PC other than the next instruction's.
// 0: not one of them; 1: yes; 2: yes, and it stores to memory.
int inblock_kind(dword w) {
    switch(OP_OP(w)) {
    case COP1: return OP_RS(w)==8?0:1; // BC1F/BC1T are branches
    case LWC1: case LDC1: case LWU: case LWL: case LWR: case LDL: case LDR:
    case ADDI: case DADDI:
        return 1;
    case SWC1: case SDC1: case SWL: case SWR: case SDL: case SDR:
        return 2;
    case SPECIAL:
        switch(OP_FUNC(w)) {
        case MULT: case MULTU: case DIV: case DIVU:
        case DMULT: case DMULTU: case DDIV: case DDIVU:
        case ADD: case SUB: case DADD: case DSUB: case SYNC:
            return 1;
        }
    }
    return 0;
}

bool compile(Block& b) {
    CodeHolder code;
    EmitError errors;
    if(code.init(runtime.environment())!=Error::kOk) return false;
    code.set_error_handler(&errors);
    Assembler a(&code);
    Label done=a.new_label();
    Label again=a.new_label();
    Label expected=a.new_label();
    // Win64: RBX is the only saved register, 32 bytes of shadow space, RSP
    // aligned to 16 at every helper call. No generated frame unwinding.
    a.push(rbx); a.sub(rsp,32); a.mov(rbx,rcx);
    a.bind(again);
    int pending=0;
    bool delay=b.slot!=0;
    bool has_store=false;
    // The last line below 0x80000000 runs into a 64-bit PC: helpers only.
    const bool fast=b.lle && !b.slot && (b.pc&~31u)!=0x7fffffe0u && statics_ready();
    const int first=int((b.pc>>2)&7), lines=8-first;
    dword next=b.pc; // the instruction after the last one compiled
    Label tail=a.new_label();
    int nlinks=0;
    bool nopslot=false; // the block ends with a NOP in a delay slot ...
    bool cop0=false;    // an earlier instruction of the block may have changed Status
    dword slotpc=0;     // ... at this address
    if(fast) b.links=new Link[kLinks]{};
    auto flush=[&]() {
        if(fast && !delay) sync_linear(a,pending,next); else advance(a,pending);
        pending=0;
    };
    int i;
    for(i=0;i<lines;i++) {
        dword w=b.words[first+i];
        dword pc=b.pc+4*i;
        int kind=branch_kind(w);
        if(kind>=0 && fast && !delay && i+1<lines && alu_ok(b.words[first+i+1])) {
            int r=native_branch(a,w,kind,pc,b.words[first+i+1],pending,tail,done,b.pc,
                                nlinks<kLinks?&b.links[nlinks]:nullptr);
            if(r) {
                if(r==2) nlinks++;
                pending=0; b.count+=2; i++; next=pc+8;
                if(kind&4) break; // a jump always leaves
                continue;
            }
        }
        if(alu(a,w)) {
            pending++; b.count++; next=pc+4;
            if(delay) { nopslot=w==0; slotpc=pc; break; }
            continue;
        }
        bool write=false;
        int bytes=memory_bytes(w,write);
        int inblock=(kind<0 && !bytes)?inblock_kind(w):0;
        if(kind<0 && !bytes && !inblock) break;
        // A branch in a delay slot is unusual but has defined interpreter
        // pipeline behavior; leave it to the interpreter initially.
        if(kind>=0 && delay) break;
        if(bytes && fast && !delay && !cop0 && !cache_dmodel && ram_ready()) {
            direct_memory(a,w,bytes,write,pending,pc,done);
            pending++; b.count++; next=pc+4;
            if(write) has_store=true;
            continue;
        }
        if(inblock && fast && !delay && !cop0) {
            bool stores=false;
            if(native_fp(a,w,pending,pc,done,stores)) {
                pending++; b.count++; next=pc+4;
                if(stores) has_store=true;
                continue;
            }
        }
        flush();
        b.count++; next=pc+4;
        if(kind>=0) { branch(a,w,kind); delay=true; }
        else {
            if(inblock) {
                a.mov(ecx,w); call(a,cpu_jit_op);
                // kernel mode and Status are no longer certain. Not reached
                // today (inblock_kind has no COP0, so MTC0 ends the block);
                // kept so that adding COP0 there can't skip the guards.
                if(OP_OP(w)==0x10) cop0=true;
                write=inblock==2;
            } else {
                a.mov(ecx,w); a.mov(edx,bytes); a.mov(r8d,write?1:0);
                call(a,cpu_jit_memory);
            }
            if(write) has_store=true;
            // HLE code is plain RAM: a store may have changed this block.
            // LLE runs the I-cache's copy, which no store reaches.
            if((write && !fast) || delay) break;
        }
        // A helper may fault, skip a likely slot, shorten the burst, or
        // transfer control. Do not run the remainder in any of those cases.
        a.cmp(field32(offsetof(State,pc)),pc+4); a.jne(done);
        a.cmp(field32(offsetof(State,bailout)),0); a.jle(done);
    }
    flush();
    // The idle loop when its branch and slot did not both run natively
    // (HLE, a branch on the last word of a line, a block entered in the
    // slot): the helper looks whether the PC is back on the branch.
    if(nopslot) { a.mov(ecx,slotpc-4); call(a,cpu_jit_idleat); }
    // Ran off the end of the line with the state complete: on to the next line.
    if(fast && !delay && i==lines && b.count && nlinks<kLinks) {
        Link *L=&b.links[nlinks++];
        L->target=next;
        emit_link(a,L,done);
    }
    a.bind(tail);
    // A loop wholly inside this visible I-cache line needs no dispatcher
    // lookup on each iteration. Native ops cannot invalidate I-cache; stores
    // and all CACHE/unsupported instructions leave host code. Keep HLE byte
    // validation at dispatch and reject extended-PC/delay-state transitions.
    if(b.count && (!has_store || fast) && !b.slot) {
        a.cmp(field32(offsetof(State,pc)),b.pc); a.jne(done);
        a.cmp(field32(offsetof(State,branchdelay)),0); a.jne(done);
        a.mov(rax,imm(reinterpret_cast<uintptr_t>(&cpu_pc64)));
        a.cmp(dword_ptr(rax),0); a.jne(done);
        Label cached=a.new_label();
        a.cmp(field32(offsetof(State,lleos)),0); a.jne(cached);
        // HLE has no guest I-cache. Validate its current mapped RAM bytes
        // before looping, including changes made by RET's hardware hook.
        a.mov(rax,imm(reinterpret_cast<uintptr_t>(&mem.lookupr[b.pc>>12])));
        a.mov(rax,qword_ptr(rax)); a.mov(ecx,b.pc&~31u); a.add(rax,rcx);
        for(int offset: {0,16}) {
            a.movdqu(x86::xmm0,x86::ptr(rax,offset));
            a.movdqu(x86::xmm1,x86::ptr(expected,offset));
            a.pcmpeqb(x86::xmm0,x86::xmm1);
            a.pmovmskb(ecx,x86::xmm0); a.cmp(ecx,65535); a.jne(done);
        }
        a.bind(cached);
        a.cmp(field32(offsetof(State,bailout)),b.count); a.jge(again);
    }
    a.bind(done); a.add(rsp,32); a.pop(rbx); a.ret();
    a.bind(expected); a.embed(b.words,sizeof(b.words));
    if(!b.count) return true; // negative cache entry: one interpreter fallback
    if(errors.error!=Error::kOk || runtime.add(&b.fn,&code)!=Error::kOk) return false;
    compiled++;
    b.serial=++serials;
    if(fast) b.entry=reinterpret_cast<BlockFn>(reinterpret_cast<byte *>(b.fn)+code.label_offset(again));
    return true;
}

// The words a block was made from: the instructions it runs plus the one
// that ended it (so a line whose rejected word becomes code is compiled
// again). Other words of the line are not this block's business: data kept
// beside code, or code another routine patched, must not force a recompile
// at every I-cache refill. HLE's native loop compares the whole line with
// the bytes embedded in the block, so HLE blocks keep whole-line identity.
bool same_words(const Block& b,const dword *words) {
    if(!b.lle) return !memcmp(b.words,words,sizeof(b.words));
    int first=int((b.pc>>2)&7), n=b.count+1;
    if(n>8-first) n=8-first;
    return !memcmp(b.words+first,words+first,n*sizeof(dword));
}

bool code_view(const dword **words,qword *generation) {
    if(cpu_pc64 || (st.pc&3) || lle_jumped) return false;
    if(st.lleos) return cache_jit_view(st.pc,words,generation)!=0;
    // HLE executable RAM aliases only. Byte-validation includes patches and
    // sees DMA/overlay replacement at each dispatch without touching RAM.
    if((st.pc&0xc0000000u)!=0x80000000u ||
       (st.pc&0x1fffffe0u)+32>(dword)mem.ramsize) return false;
    // The line cannot cross a lookup page. Old x86 GROUP markers, if any,
    // are unsupported here and go through mem_readop in the interpreter.
    *words=memdatar(st.pc&~31u); *generation=0;
    return true;
}
}

int cpu_jit_available(void) { return !failed; }
int cpu_jit_selected(void) { return selected; }
int cpu_jit_select(int enabled) {
    if(enabled && failed) return 0;
    if(selected!=(enabled!=0)) cpu_jit_clear();
    selected=enabled!=0;
    return 1;
}
void cpu_jit_clear(void) {
    // A helper called from native code (a store that resets or reloads the
    // machine) must not free the code it returns into.
    if(running) { clear_pending=true; return; }
    clear_pending=false;
    for(auto& b:blocks) { delete[] b.links; b=Block{}; }
    pending_link=nullptr;
    ram_state=0;
    // The pinned allocator's soft reset reinserts a retained block without
    // clearing its ArenaTree links. Once allocations span several blocks this
    // asserts (or retains dangling links in release). Discard every block.
    runtime.reset(ResetPolicy::kHard);
}
void cpu_jit_stats(void) {
    print("x64 JIT: %s, %llu compiled blocks, %llu native instructions, %llu fallback, %llu branches, %llu memory\n",
          selected?"selected":"off",compiled,cpu_jit_native_ops,cpu_jit_fallback_ops,cpu_jit_branches,cpu_jit_memory_ops);
    print("x64 JIT: %llu blocks replaced by another address, %llu by changed code, %llu chained exits, %llu interpreted in a block\n",replaced,changed,cpu_jit_chains,cpu_jit_inblock_ops);
    print("x64 JIT: %llu direct RAM sites, %llu native FPU sites compiled\n",cpu_jit_direct_sites,cpu_jit_fp_sites);
    { // what the interpreter still runs inside blocks, the largest first
        static const char *group[6]={"op","cop1 move","S","D","W","L"};
        static const int start[7]={0,JIT_HIST_COP1MOVE,JIT_HIST_S,JIT_HIST_D,JIT_HIST_W,JIT_HIST_L,JIT_HIST_COP1REST};
        bool used[JIT_HIST_SIZE]={};
        for(int n=0;n<14;n++) {
            int best=-1;
            for(int k=0;k<JIT_HIST_SIZE;k++) if(!used[k] && cpu_jit_ophist[k] && (best<0 || cpu_jit_ophist[k]>cpu_jit_ophist[best])) best=k;
            if(best<0) break;
            used[best]=true;
            int g=0;
            while(g<6 && best>=start[g+1]) g++;
            if(g==6) print("x64 JIT:   in-block cop1 other: %llu\n",cpu_jit_ophist[best]);
            else print("x64 JIT:   in-block %s %i: %llu\n",group[g],best-start[g],cpu_jit_ophist[best]);
        }
    }
}
void cpu_jit_exec(void) {
    if(!selected || failed || st.breakpoints || st.dumpops || st.dumptrace || prof_opon) { c_exec(); return; }
#ifdef DK64_DIAGNOSTICS
    c_exec(); return;
#endif
    pending_link=nullptr;
    while(st.bailout>0) {
        Link *link=pending_link;
        pending_link=nullptr;
        const dword *words=nullptr;
        qword generation=0;
        if(code_view(&words,&generation)) {
            // The PC is aligned here, so bit 0 can carry the delay-slot state.
            unsigned set=(dword((st.pc|(st.branchdelay?1u:0u))*2654435761u)>>16)&(kSets-1);
            Block *way=&blocks[set*2];
            auto match=[](const Block& c) { return c.pc==st.pc && c.slot==st.branchdelay && c.lle==st.lleos; };
            if(match(way[0])) recent[set]=0;
            else if(match(way[1])) recent[set]=1;
            else recent[set]=way[0].pc==1?0:way[1].pc==1?1:!recent[set]; // empty, else the older one
            Block& b=way[recent[set]];
            // Generated operations use runtime checked bridges and do not
            // specialize Status or HLE/LLE mode. Eligibility is checked above;
            // a mode/Status transition requires byte validation, not emission.
            bool same_context=b.pc==st.pc && b.slot==st.branchdelay && b.lle==st.lleos;
            bool same_code=same_context && st.lleos &&
                           b.status==st.mmu[12].d && b.tlb==lle_tlbgen && b.generation==generation;
            if(!same_code && same_context && same_words(b,words)) {
                // An I-cache conflict/refill often exposes exactly the same
                // instructions. Revalidate the bytes, then reuse host code.
                b.generation=generation; b.tlb=lle_tlbgen;
                b.status=st.mmu[12].d; b.lle=st.lleos; same_code=true;
            }
            if(!same_code) {
                if(b.fn) { if(same_context) changed++; else replaced++; }
                if(link && link>=b.links && link<b.links+kLinks) link=nullptr; // its own block goes
                drop(b); b.pc=st.pc; b.status=st.mmu[12].d;
                b.lle=st.lleos; b.slot=st.branchdelay; b.tlb=lle_tlbgen;
                b.generation=generation; memcpy(b.words,words,sizeof(b.words));
                if(!compile(b)) {
                    failed=true; selected=false;
                    print("x64 JIT allocation/emission failed; using interpreter.\n");
                    c_exec(); return;
                }
            }
            if(link && b.entry && link->target==st.pc && !st.branchdelay) {
                link->genp=cache_jit_genptr(st.pc); link->gen=generation;
                link->serialp=&b.serial; link->serial=b.serial;
                link->status=st.mmu[12].d; link->tlb=lle_tlbgen;
                link->count=b.count; link->fn=b.entry;
            }
            if(b.fn && st.bailout>=b.count) {
                running=true; b.fn(&st); running=false;
                if(clear_pending) cpu_jit_clear();
                continue;
            }
        }
        cpu_jit_fallback_ops++;
        c_execsingle();
    }
}
#endif
