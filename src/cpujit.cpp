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
using x86::qword_ptr; using x86::dword_ptr;

qword cpu_jit_native_ops, cpu_jit_fallback_ops;
qword cpu_jit_branches, cpu_jit_memory_ops;
qword cpu_jit_chains;
qword cpu_jit_inblock_ops;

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
        flush();
        b.count++; next=pc+4;
        if(kind>=0) { branch(a,w,kind); delay=true; }
        else {
            if(inblock) {
                a.mov(ecx,w); call(a,cpu_jit_op);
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
    // The pinned allocator's soft reset reinserts a retained block without
    // clearing its ArenaTree links. Once allocations span several blocks this
    // asserts (or retains dangling links in release). Discard every block.
    runtime.reset(ResetPolicy::kHard);
}
void cpu_jit_stats(void) {
    print("x64 JIT: %s, %llu compiled blocks, %llu native instructions, %llu fallback, %llu branches, %llu memory\n",
          selected?"selected":"off",compiled,cpu_jit_native_ops,cpu_jit_fallback_ops,cpu_jit_branches,cpu_jit_memory_ops);
    print("x64 JIT: %llu blocks replaced by another address, %llu by changed code, %llu chained exits, %llu interpreted in a block\n",replaced,changed,cpu_jit_chains,cpu_jit_inblock_ops);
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
