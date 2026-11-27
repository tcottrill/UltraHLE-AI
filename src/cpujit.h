#pragma once

/* Host code and statistics are deliberately outside the saved CPU state. */
#ifdef __cplusplus
extern "C" {
#endif

void c_execsingle(void);
#ifdef UHLE_X64_JIT
int cpu_jit_available(void);
int cpu_jit_select(int enabled);
int cpu_jit_selected(void);
void cpu_jit_exec(void);
void cpu_jit_clear(void);
void cpu_jit_stats(void);
extern qword cpu_jit_native_ops, cpu_jit_fallback_ops;
extern qword cpu_jit_branches, cpu_jit_memory_ops;
extern qword cpu_jit_chains; /* block exits that went straight to the next block */
void cpu_jit_advance(int count);
/* kind: conditional=0, likely=1, link=2, jump=4, register jump=8. */
void cpu_jit_branch(dword opcode, int taken, int kind);
void cpu_jit_memory(dword opcode, int bytes, int write);
/* One instruction through the interpreter's own c_execop, from inside a block. */
void cpu_jit_op(dword opcode);
extern qword cpu_jit_inblock_ops;
/* cpu_jit_op calls by kind (cumulative, like the other counters): 0..63 the
   major opcode; COP1: the moves by rs, then S, D, W and L by func, then the
   rest. Bucketed in cpuc.c cpu_jit_op, named in cpujit.cpp cpu_jit_stats. */
#define JIT_HIST_COP1MOVE 64   /* + rs (0..15) */
#define JIT_HIST_S        96   /* + func */
#define JIT_HIST_D        160
#define JIT_HIST_W        224
#define JIT_HIST_L        288
#define JIT_HIST_COP1REST 352
#define JIT_HIST_SIZE     353
extern qword cpu_jit_ophist[JIT_HIST_SIZE];
extern qword cpu_jit_fp_sites; /* FPU instructions compiled natively */
extern qword cpu_jit_direct_sites; /* loads and stores compiled as direct RAM access */
/* cpuc.c's private pipeline variables, written directly by LLE blocks. */
typedef struct {
    qword *icount, *next64, *brto64;
    dword *pcnext, *brto, *bthi;
    int *br, *bt64;
    int *physnone;   /* cleared by the load/store fast path */
    qword *sidefx;   /* cpu_sidefx: counted by every store and LWC1/LDC1 (cpuc.c op_readmem) */
    dword *fprhi;    /* fpr_hi[32]: the FPU registers' upper halves (cpuc.c) */
} CpuJitStatics;
void cpu_jit_statics(CpuJitStatics *s);
void cpu_jit_memio(void);
void cpu_jit_idle(void); /* a native branch to itself with a NOP slot was taken */
void cpu_jit_idleat(dword branchpc); /* a NOP delay slot ran through cpu_jit_advance */
#else
static int cpu_jit_available(void) { return 0; }
static int cpu_jit_select(int enabled) { return !enabled; }
static int cpu_jit_selected(void) { return 0; }
static void cpu_jit_exec(void) { c_exec(); }
static void cpu_jit_clear(void) { }
static void cpu_jit_stats(void) { print("x64 JIT is not available in this build.\n"); }
#endif

/* Returns the CPU-visible I-cache line (kernel mode; KSEG0 or a cached
   TLB-mapped page in RDRAM) after the current fetch only. */
int cache_jit_view(dword pc, const dword **words, qword *generation);
const qword *cache_jit_genptr(dword pc);

#ifdef __cplusplus
}
#endif
