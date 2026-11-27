// Cart state - Info on cart (not saved/loaded)

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

// cart.pak: what is plugged into controller 1
#define PAK_MEMORY 0 // Controller Pak (saves in saves\<title>.mpk)
#define PAK_RUMBLE 1 // Rumble Pak
#define PAK_NONE   2
#define PAK_CONTROLLER 3 // Controller Pak only: no Rumble Pak answer at 0x8000

typedef struct
{
    byte* data;
    int    size;
    int    mapped;
    void*  mapfilehandle; // HANDLE (void* so this header needs no windows.h)
    void*  maphandle;     // HANDLE
    int    fileflip; // original flipstate in file

    // cart name and info
    char   cartname[256]; // filename
    char   symname[256];  // symfilename
    char   title[32];     // title from rom header (0x20)

    // bootloader info
    dword  codebase;
    dword  codesize;

    // optional hints for os detection
    dword  osrangestart;
    dword  osrangeend;

    // modeflags
    int    simplegfx;
    int    isdocalls;
    int    ismario;  // debug
    int    iszelda;
    int    iswaverace;
    int    isfzero;
    int    framesync;
    int    bootloader;
    int    fbwrite;  // write presented frames back to RDRAM (ultra.ini)
    int    eeprom16k; // EEPROM is 16Kbit, not 4Kbit (ultra.ini eeprom=16)
    int    cic;       // CIC chip from the IPL3 word sum (boot.c), e.g. 6102
    int    keepframe; // don't clear the color buffer between frames (ultra.ini)
    int    countperop; // LLE: Count ticks per instruction, 0 = 3/4 (ultra.ini)
    int    dcache;     // LLE: 1 keeps the D-cache model (ultra.ini dcache=1); default off, see cpucache.c
    int    cpuslice;   // LLE: CPU instructions between RSP/interrupt updates; 0 = default
    int    cpucore;    // 0 = GUI default, 1 = interpreter, 2 = Windows x64 JIT
    int    countrate;  // LLE: Count ticks per instruction only, without countperop's
                       // frame hold and CPU-timed AI (ultra.ini)
    int    hostpaced;  // LLE: 1 = the old pacing: no instruction budget per frame, the
                       // CPU runs until the host's retrace (ultra.ini hostpaced=1)
    int    pak;        // controller accessory: PAK_MEMORY (0), PAK_RUMBLE, PAK_NONE (ultra.ini pak=)
    int    rspgfx;     // LLE: gfx tasks run on the RSP interpreter, raw RDP (ultra.ini)
    int    rdptime;    // LLE: the DP interrupt waits for the RDP's fill time, from the
                       // pixels the task covered (ultra.ini rdptime=1; replaces gfxtime)
    int    rdpscale;   // *** HACK ***: percent on the RDP time model, no hardware basis
                       // (ultra.ini rdpscale=; see the HACK note at gfx_rdpscale in rdp.c)
    dword  rdpscaleif[2]; // *** HACK ***: rdpscale counts only while the RDRAM word at
                       // [0] holds the value [1] (ultra.ini rdpscaleif=ADDR:VALUE)
    int    rsptime;    // LLE, HLE graphics: the task's microcode also runs on the RSP
                       // interpreter, for its timing only (ultra.ini rsptime=1)
    int    musyxhle;   // MusyX audio tasks run by musyx.c, not the RSP (ultra.ini)
    int    rspaudio;   // audio tasks run their microcode on the RSP, no sound list HLE (ultra.ini)
    int    vifb;       // the game draws in its frame buffer with the CPU too: RDP drawing goes
                       // through RDRAM and the VI's buffer is what is shown (ultra.ini)
    int    gfxtime;    // a gfx task reports done this many ms after it starts (ultra.ini);
                       // LLE: added to the DP interrupt's delay, in the game's time
    int    depthwrite; // copy GL depth to the N64 depth image at task completion

    // gfx and sound modes
    int    dlist_diddlyvx;
    int    dlist_zelda;
    int    dlist_wavevx;
    int    dlist_wrusvx; // Fast3D variant of Wave Race 64 (US): see rsp_cmd_basic G_VTX
    int    dlist_geyevx;
    int    slist_type; // 0=mario, 1=zelda, 2=banjo

    // notes on what has happened for this cart
    int    first_rcp;  // 0=not yet happened
    int    first_pad;
} Cart;

extern Cart  cart; // cart.c

// NOTES:
// - opening a cart *should* free the previous cart, not tested though
// - '!cart' means open cart with memory mapping (if possible)
// - '*cart' means cart is DEMO.ROM and signals special os-call detection mode

void cart_open(char* fname, int memmap); // open a cart

// these are currently only used internally by cart_open:
void cart_dummy(void);        // create a dummy cart (used when loading fails)
void cart_free(void);         // free cart
int cart_map(char* fname);    // map cart into memory (fast!)
int  cart_load(char* fname);  // load cart into memory (slow)
int  cart_save(char* fname);  // save cart image (not used)
int  cart_check(char* fname); // check byte order (returns flipcode)
void cart_flip(int flip);     // flip cart (based on flipcode)
void cart_flipheader(char* header);

#ifdef __cplusplus
};
#endif
