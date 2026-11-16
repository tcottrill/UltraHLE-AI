// Legacy recompiler entry points. Windows x64 uses the optional cpujit backend;
// portable x64 builds retain the interpreter. Empty in the x86 build.

#include "ultra.h"
#include "cpujit.h"

#if defined(_M_X64) || defined(__x86_64__)

void a_exec(void)              { cpu_jit_exec(); }
void a_clearcodecache(void)    { cpu_jit_clear(); mem.groupnum=0; mem.codeused=0; }
void a_cleardeadgroups(void)   { }
void a_compilegroupat(dword x) { (void)x; print("x64 blocks compile on execution.\n"); }
void a_stats(void)             { cpu_jit_stats(); }
void a_stats2(void)            { a_stats(); }
void a_stats3(void)            { a_stats(); }

#endif
