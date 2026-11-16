#ifdef _WIN32
#include <windows.h>
#include <mmsystem.h>
#include <dbghelp.h>
#else
#include <time.h>
#endif
#include "ultra.h"
#include "rsp_cxd4.h"

#ifdef _WIN32
#pragma comment(lib,"dbghelp.lib")
#pragma comment(lib,"winmm.lib")
#endif

// the host's high resolution clock: perf_now() counts perf_hz a second
static qint perf_hz;
static int  initdone;

static qint perf_now(void)
{
#ifdef _WIN32
    LARGE_INTEGER pc;
    QueryPerformanceCounter(&pc);
    return(pc.QuadPart);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC,&ts);
    return((qint)ts.tv_sec*1000000000+ts.tv_nsec);
#endif
}

static void perf_init(void)
{
    if(initdone) return;
#ifdef _WIN32
    {
        LARGE_INTEGER f;
        if(!QueryPerformanceFrequency(&f))
        {
            exception("This computer does not support Pentium Performance Counter\n");
        }
        perf_hz=f.QuadPart;
    }
#else
    perf_hz=1000000000;
#endif
    initdone=1;
}

#define PERF_ZERO(t) (*(qint *)(t)->perf_zero)

void timer_reset(Timer *t)
{
    perf_init();
    PERF_ZERO(t)=perf_now();
}

int  timer_us(Timer *t)
{
    return((int)(1000000*(perf_now()-PERF_ZERO(t))/perf_hz));
}

int  timer_ms(Timer *t)
{
    return((int)(1000*(perf_now()-PERF_ZERO(t))/perf_hz));
}

int  timer_usreset(Timer *t)
{
    qint pc=perf_now();
    int  r=(int)(1000000*(pc-PERF_ZERO(t))/perf_hz);
    PERF_ZERO(t)=pc;
    return(r);
}

int  timer_msreset(Timer *t)
{
    qint pc=perf_now();
    int  r=(int)(1000*(pc-PERF_ZERO(t))/perf_hz);
    PERF_ZERO(t)=pc;
    return(r);
}

/****************************************************************************
** Performance buckets (timer.h). A bucket entered again before it ends
** (nested) counts only the outer span.
*/

static qint prof_start[PROF_N],prof_sum[PROF_N],prof_wall;
static int      prof_depth[PROF_N];

void prof_begin(int i)
{
    if(prof_depth[i]++) return;
    prof_start[i]=perf_now();
}

void prof_end(int i)
{
    if(prof_depth[i]<=0 || --prof_depth[i]) return;
    prof_sum[i]+=perf_now()-prof_start[i];
}

/****************************************************************************
** Sampling profiler (command 'sample 1'): a thread reads the emulation
** thread's instruction pointer about 1000 times a second, and every report
** lists the functions the samples fell in (inlined ones by their own name;
** needs the .pdb). The thread sampled is the one that calls prof_report.
*/

volatile int       prof_opclass;
int                prof_opon;
unsigned long long prof_opcount[OPC_N];

#ifdef _WIN32

#define SAMPLE_MAX   8192
#define SAMPLE_NAMES 512
#define SAMPLE_HASH  4096
#define SAMPLE_TOP   24

typedef struct
{
    char name[96];
    int  count;
} SampleName;

static DWORD64       sample_ip[SAMPLE_MAX];
static DWORD64       sample_caller[SAMPLE_MAX]; // the emulator's frame under a sample outside the exe, 0: none
static DWORD64       sample_exelo,sample_exehi; // the exe's image range
static dword         sample_guestpc[SAMPLE_MAX]; // guest PC while the CPU thread is suspended
static unsigned char sample_cls[SAMPLE_MAX]; // prof_opclass at each sample
static volatile LONG sample_n,sample_on,sample_hold;
static HANDLE        sample_target,sample_thread;
static SampleName    sample_name[SAMPLE_NAMES]; // [0] collects what didn't fit
static int           sample_names;
static DWORD64       sample_haship[SAMPLE_HASH];
static short         sample_hashname[SAMPLE_HASH];

static DWORD WINAPI sample_main(LPVOID arg)
{
    CONTEXT c;
    timeBeginPeriod(1);
    while(sample_on)
    {
        Sleep(1);
        if(sample_hold || sample_n>=SAMPLE_MAX) continue;
        if(SuspendThread(sample_target)==(DWORD)-1) continue;
#ifdef _WIN64
        c.ContextFlags=CONTEXT_FULL;
#else
        c.ContextFlags=CONTEXT_CONTROL;
#endif
        if(GetThreadContext(sample_target,&c))
        {
#ifdef _WIN64
            sample_ip[sample_n]=c.Rip;
            // A sample in a system or driver DLL: walk up to the emulator's
            // own function that called out, so the report can say who did.
            sample_caller[sample_n]=0;
            if(sample_exelo && (c.Rip<sample_exelo || c.Rip>=sample_exehi))
            {
                CONTEXT u=c;
                int     depth;
                for(depth=0;depth<48;depth++)
                {
                    DWORD64           base=0,establisher=0;
                    PVOID             handler=NULL;
                    PRUNTIME_FUNCTION f=RtlLookupFunctionEntry(u.Rip,&base,NULL);
                    if(!f)
                    { // a leaf: the return address is on top of the stack
                        DWORD64 ret=0;
                        if(!ReadProcessMemory(GetCurrentProcess(),(LPCVOID)u.Rsp,&ret,8,NULL)) break;
                        u.Rip=ret;
                        u.Rsp+=8;
                    }
                    else RtlVirtualUnwind(UNW_FLAG_NHANDLER,base,u.Rip,f,&u,&handler,&establisher,NULL);
                    if(!u.Rip) break;
                    if(u.Rip>=sample_exelo && u.Rip<sample_exehi)
                    {
                        sample_caller[sample_n]=u.Rip;
                        break;
                    }
                }
            }
#else
            sample_ip[sample_n]=c.Eip;
#endif
            sample_guestpc[sample_n]=st.pc;
            sample_cls[sample_n++]=(unsigned char)prof_opclass;
        }
        ResumeThread(sample_target);
    }
    timeEndPeriod(1);
    return(0);
}

void prof_sample(int on)
{
    sample_on=on;
    prof_opon=(on==1); // 2: host functions only, the selected core keeps running
    prof_opclass=OPC_OUTSIDE;
    memset(prof_opcount,0,sizeof(prof_opcount));
    if(!on && sample_thread)
    {
        WaitForSingleObject(sample_thread,1000);
        CloseHandle(sample_thread);
        CloseHandle(sample_target);
        sample_thread=sample_target=NULL;
        sample_n=0;
    }
}

// the name's index in sample_name for an instruction pointer
static int sample_resolve(DWORD64 ip)
{
    HANDLE             proc=GetCurrentProcess();
    char               buf[sizeof(SYMBOL_INFO)+256],text[96];
    SYMBOL_INFO       *si=(SYMBOL_INFO *)buf;
    IMAGEHLP_MODULE64  mod;
    DWORD64            disp=0;
    DWORD              ctx=0,frame=0;
    int                h=(int)((ip*0x9E3779B97F4A7C15ull)>>52)&(SAMPLE_HASH-1);
    int                i,ok;

    if(sample_haship[h]==ip) return(sample_hashname[h]);

    memset(buf,0,sizeof(buf));
    si->SizeOfStruct=sizeof(SYMBOL_INFO);
    si->MaxNameLen=255;
    memset(&mod,0,sizeof(mod));
    mod.SizeOfStruct=sizeof(mod);
    if(SymAddrIncludeInlineTrace(proc,ip) &&
       SymQueryInlineTrace(proc,ip,0,ip,ip,&ctx,&frame))
    {
        ok=SymFromInlineContext(proc,ip,ctx,&disp,si);
    }
    else ok=SymFromAddr(proc,ip,&disp,si);
    if(!SymGetModuleInfo64(proc,ip,&mod)) strcpy(mod.ModuleName,"?");
    _snprintf(text,sizeof(text)-1,"%s!%s",mod.ModuleName,ok?si->Name:"?");
    text[sizeof(text)-1]=0;

    for(i=1;i<sample_names;i++)
    {
        if(!strcmp(sample_name[i].name,text)) break;
    }
    if(i>=sample_names)
    {
        if(sample_names<SAMPLE_NAMES)
        {
            i=sample_names++;
            strcpy(sample_name[i].name,text);
            sample_name[i].count=0;
        }
        else i=0;
    }
    sample_haship[h]=ip;
    sample_hashname[h]=(short)i;
    return(i);
}

#else // no sampling profiler on this platform: 'sample 1' counts instruction classes only

static unsigned char sample_cls[1];
static volatile int  sample_on;

void prof_sample(int on)
{
    sample_on=on;
    prof_opon=(on==1); // 2: host functions only, the selected core keeps running
    prof_opclass=OPC_OUTSIDE;
    memset(prof_opcount,0,sizeof(prof_opcount));
}

#endif

// each instruction class: its share of the host's time (all samples, waits
// included), of the instructions run, and the host time for one instruction
static void opclass_report(int n,double wall)
{
    static const char *name[OPC_N]={"outside cpu","fetch","pipeline","alu32","alu64",
        "mul/div32","mul/div64","branch","load","load64","store","store64","fpu ld/st",
        "fpu.s","fpu.d","fpu cvt","fpu cmp","fpu move","cop0/cache","other"};
    unsigned long long total=0;
    int cnt[OPC_N],i;
    memset(cnt,0,sizeof(cnt));
    for(i=0;i<n;i++) if(sample_cls[i]<OPC_N) cnt[sample_cls[i]]++;
    for(i=OPC_ALU32;i<OPC_N;i++) total+=prof_opcount[i];
    for(i=0;i<OPC_N;i++)
    {
        double t=n>0?(double)cnt[i]/n:0.0;
        if(!cnt[i] && !prof_opcount[i]) continue;
        if(i<OPC_ALU32)
            print("opclass: %-11s %5.1f%% of time\n",name[i],100.0*t);
        else
            print("opclass: %-11s %5.1f%% of time %5.1f%% of instructions %6.1f ns each\n",
                  name[i],100.0*t,total?100.0*prof_opcount[i]/total:0.0,
                  prof_opcount[i]?t*wall*1e9/prof_opcount[i]:0.0);
        prof_opcount[i]=0;
    }
}

#ifndef _WIN32
static void sample_report(double wall)
{
    if(sample_on) opclass_report(0,wall);
}
#else
static void sample_report(double wall)
{
    static int syminit;
    int i,j,n,best;

    if(!sample_on) return;
    if(!sample_thread)
    { // first report: this is the thread to sample
        if(!DuplicateHandle(GetCurrentProcess(),GetCurrentThread(),GetCurrentProcess(),
                            &sample_target,0,FALSE,DUPLICATE_SAME_ACCESS)) return;
        sample_n=0;
#ifdef _WIN64
        {
            byte *image=(byte *)GetModuleHandle(NULL);
            IMAGE_NT_HEADERS *nt=(IMAGE_NT_HEADERS *)(image+((IMAGE_DOS_HEADER *)image)->e_lfanew);
            sample_exelo=(DWORD64)(uintptr_t)image;
            sample_exehi=sample_exelo+nt->OptionalHeader.SizeOfImage;
        }
#endif
        sample_thread=CreateThread(NULL,0,sample_main,NULL,0,NULL);
        return;
    }
    sample_hold=1;
    if(!syminit)
    {
        SymSetOptions(SYMOPT_LOAD_LINES|SYMOPT_UNDNAME|SYMOPT_DEFERRED_LOADS);
        SymInitialize(GetCurrentProcess(),NULL,TRUE);
        strcpy(sample_name[0].name,"(other)");
        sample_names=1;
        syminit=1;
    }
    n=sample_n;
    if(n>SAMPLE_MAX) n=SAMPLE_MAX;
    for(i=0;i<sample_names;i++) sample_name[i].count=0;
    for(i=0;i<n;i++) sample_name[sample_resolve(sample_ip[i])].count++;
    print("sample: %i samples\n",n);
    opclass_report(n,wall);
    { // Diagnostic: 256-byte guest-code buckets, excluding host waits/rendering.
        // Any address: games run from TLB-mapped code too (Conker's at
        // 0x10000000 and 0x15000000, Factor 5's at 0x40000000). With
        // `sample 2` the class is not tagged, so every sample counts.
        #define GUESTBUCKETS 16384
        static dword guestpc[GUESTBUCKETS];
        static int   guest[GUESTBUCKETS];
        int active=0;
        memset(guest,0,sizeof(guest));
        for(i=0;i<n;i++)
            if(sample_cls[i]!=OPC_OUTSIDE || !prof_opon)
            {
                dword key=sample_guestpc[i]>>8;
                int   h=(int)((key*2654435761u)>>18)&(GUESTBUCKETS-1),tries;
                for(tries=0;tries<64 && guest[h] && guestpc[h]!=key;tries++) h=(h+1)&(GUESTBUCKETS-1);
                if(guest[h] && guestpc[h]!=key) continue; // table crowded here: drop
                guestpc[h]=key;
                guest[h]++;
                active++;
            }
        for(j=0;j<16 && active;j++)
        {
            best=0;
            for(i=1;i<GUESTBUCKETS;i++) if(guest[i]>guest[best]) best=i;
            if(!guest[best]) break;
            print("guestpc: %08X %5.1f%% (%i/%i CPU samples)\n",
                  guestpc[best]<<8,100.0*guest[best]/active,guest[best],active);
            guest[best]=0;
        }
        #undef GUESTBUCKETS
    }
    for(j=0;j<SAMPLE_TOP && n>0;j++)
    {
        best=0;
        for(i=1;i<sample_names;i++)
        {
            if(sample_name[i].count>sample_name[best].count) best=i;
        }
        if(sample_name[best].count<=0) break;
        print("sample: %5.1f%% %s\n",100.0*sample_name[best].count/n,sample_name[best].name);
        sample_name[best].count=0;
    }
#ifdef _WIN64
    // samples outside the exe, by the emulator function that called out
    for(i=0;i<sample_names;i++) sample_name[i].count=0;
    for(i=0;i<n;i++) if(sample_caller[i]) sample_name[sample_resolve(sample_caller[i])].count++;
    for(j=0;j<12 && n>0;j++)
    {
        best=0;
        for(i=1;i<sample_names;i++)
        {
            if(sample_name[i].count>sample_name[best].count) best=i;
        }
        if(sample_name[best].count<=0) break;
        print("sample-via: %5.1f%% outside the exe, called from %s\n",
              100.0*sample_name[best].count/n,sample_name[best].name);
        sample_name[best].count=0;
    }
#endif
    sample_n=0;
    sample_hold=0;
}
#endif

// ms per second of wall time for each bucket since the last report, and the
// frame rate the emulated retraces came at
void prof_report(int retraces)
{
    static const char *name[PROF_N]={"burst","rsp","rdp","present","audio","wait"};
    qint   pc;
    double wall,ms[PROF_N];
    int    i;

    perf_init();
    pc=perf_now();
    if(!prof_wall) { prof_wall=pc; return; }
    wall=(double)(pc-prof_wall)/perf_hz;
    prof_wall=pc;
    if(wall<=0) return;
    print("perf: %.1f s, %.1f VI/s;",wall,retraces/wall);
    for(i=0;i<PROF_N;i++)
    {
        ms[i]=1000.0*prof_sum[i]/perf_hz/wall;
        print(" %s %.0f",name[i],ms[i]);
        prof_sum[i]=0;
    }
    print(" ms/s (rsp includes rdp; burst includes rsp, rdp, audio)\n");
    { // instructions a second, and the host's time for one
        static qword lastcpu,lastrsp;
        qword  cpu=st.cputime,rsp=rsp_cxd4_ran();
        double c=(double)(cpu-lastcpu)/wall,r=(double)(rsp-lastrsp)/wall;
        double cms=ms[PROF_BURST]-ms[PROF_RSP]-ms[PROF_AUDIO]-ms[PROF_PRESENT];
        double rms=ms[PROF_RSP]-ms[PROF_RDP];
        print("perf: cpu %.1f M instructions/s at %.1f ns, rsp %.1f M at %.1f ns\n",
            c/1e6,c>0?cms*1e6/c:0.0,r/1e6,r>0?rms*1e6/r:0.0);
        {
            extern qword cpu_idle_ops; // cpuc.c cpu_idleskip
            static qword lastidle;
            double idle=(double)(cpu_idle_ops-lastidle)/wall;
            if(idle>0) print("perf: idle loop %.1f M instructions/s counted without running (%.0f%% of the CPU's)\n",
                             idle/1e6,c>0?100.0*idle/c:0.0);
            lastidle=cpu_idle_ops;
        }
        {
            extern int rdp_presents[7]; // rdp.c
            int k,total=0;
            for(k=0;k<7;k++) total+=rdp_presents[k];
            if(total)
                print("perf: presents %.1f/s: VI origin %.1f, new image %.1f, other buffer %.1f, unasked %.1f, RDRAM picture %.1f, other %.1f; %.1f ms each\n",
                      total/wall,rdp_presents[4]/wall,rdp_presents[1]/wall,rdp_presents[2]/wall,
                      rdp_presents[5]/wall,rdp_presents[6]/wall,(rdp_presents[0]+rdp_presents[3])/wall,
                      ms[PROF_PRESENT]*wall/total);
            for(k=0;k<7;k++) rdp_presents[k]=0;
        }
#ifdef _WIN32
        {
            extern int    x_rttread_calls,x_rttread_pixels,x_rttread_skipped; // xgl_fbo.c
            extern double x_rttread_ms;
            if(x_rttread_calls || x_rttread_skipped)
                print("perf: render-target readback %.0f calls/s, %.0f pixels each, %.1f ms/s (%.2f ms each), %.0f/s skipped as unchanged\n",
                      x_rttread_calls/wall,x_rttread_calls?(double)x_rttread_pixels/x_rttread_calls:0.0,
                      x_rttread_ms/wall,x_rttread_calls?x_rttread_ms/x_rttread_calls:0.0,x_rttread_skipped/wall);
            x_rttread_calls=x_rttread_pixels=x_rttread_skipped=0;
            x_rttread_ms=0;
        }
#endif
        lastcpu=cpu;
        lastrsp=rsp;
    }
    sample_report(wall);
}



