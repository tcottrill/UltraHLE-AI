/*
 * Windows PCM output, adapted from Tim Cottrill's Tempest mixer.c streaming
 * path and AAE xaudio2_backend.cpp (2022-2026).
 * One source voice: the emulator already mixes stereo signed 16-bit PCM.
 * All control calls run on the emulator thread; XAudio2 owns queued slots
 * until they finish. No callback accesses emulator state.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <xaudio2.h>
#include <stdio.h>
#include <string.h>
#include "sound.h"

#pragma comment(lib, "ole32.lib")
extern void print(char *format, ...);

#define BUFSIZE (256 * 1024)
#define SLOT_BYTES 65536
#define SLOT_COUNT XAUDIO2_MAX_QUEUED_BUFFERS

static IXAudio2 *engine;
static IXAudio2MasteringVoice *master;
static IXAudio2SourceVoice *voice;
static int com_owned;
static int bufrate = 32000;
static BYTE slots[SLOT_COUNT][SLOT_BYTES];
static unsigned next_slot;
static UINT64 submitted;       /* bytes submitted to this voice */
static UINT64 position_base;   /* preserves the cursor across resync */
static BYTE history[BUFSIZE];  /* diagnostic snapshot, never used by XAudio2 */
static unsigned history_pos;

static int xa_failed(HRESULT hr, const char *operation)
{
    if (SUCCEEDED(hr)) return 0;
    print("sound: XAudio2 %s failed: %08lX\n", operation, (unsigned long)hr);
    return 1;
}

void sound_stop(void)
{
    /* DestroyVoice waits until XAudio2 is finished reading the slots. */
    if (voice) { IXAudio2SourceVoice_DestroyVoice(voice); voice = NULL; }
    if (master) { IXAudio2MasteringVoice_DestroyVoice(master); master = NULL; }
    if (engine) { IXAudio2_Release(engine); engine = NULL; }
    if (com_owned) { CoUninitialize(); com_owned = 0; }
    next_slot = 0;
    submitted = position_base = 0;
}

int sound_init(int rate)
{
    HRESULT hr;
    (void)rate;
    if (engine) return 0;
    hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (SUCCEEDED(hr)) com_owned = 1;
    else if (hr != RPC_E_CHANGED_MODE) {
        xa_failed(hr, "COM initialization");
        return -1;
    }
    if (xa_failed(XAudio2Create(&engine, 0, XAUDIO2_DEFAULT_PROCESSOR), "create"))
        goto fail;
    if (xa_failed(IXAudio2_CreateMasteringVoice(engine, &master, 2,
            XAUDIO2_DEFAULT_SAMPLERATE, 0, NULL, NULL, AudioCategory_GameEffects),
            "mastering voice"))
        goto fail;
    return 0;
fail:
    sound_stop();
    return -1;
}

static int create_source(void)
{
    WAVEFORMATEX format;
    memset(&format, 0, sizeof(format));
    format.wFormatTag = WAVE_FORMAT_PCM;
    format.nChannels = 2;
    format.nSamplesPerSec = bufrate;
    format.wBitsPerSample = 16;
    format.nBlockAlign = 4;
    format.nAvgBytesPerSec = bufrate * 4;
    return xa_failed(IXAudio2_CreateSourceVoice(engine, &voice, &format,
        XAUDIO2_VOICE_NOPITCH, 1.0f, NULL, NULL, NULL), "source voice") ? -1 : 0;
}

int sound_buffered(void)
{
    XAUDIO2_VOICE_STATE state;
    UINT64 played;
    if (!voice) return 0;
    IXAudio2SourceVoice_GetState(voice, &state, 0);
    played = state.SamplesPlayed * 4;
    return played < submitted ? (int)(submitted - played) : 0;
}

int sound_position(int *bufsizeptr)
{
    XAUDIO2_VOICE_STATE state;
    if (bufsizeptr) *bufsizeptr = BUFSIZE;
    if (!voice) return (int)(position_base % BUFSIZE);
    IXAudio2SourceVoice_GetState(voice, &state, 0);
    return (int)((position_base + state.SamplesPlayed * 4) % BUFSIZE);
}

/* NULL is internal silence; public sound_add rejects it. */
static int enqueue(const void *data, unsigned bytes)
{
    XAUDIO2_VOICE_STATE state;
    XAUDIO2_BUFFER buffer;
    unsigned first;
    if (!voice) return -2;
    IXAudio2SourceVoice_GetState(voice, &state, 0);
    /* FIFO completion means next_slot is free whenever the queue is not full.
       Never advance the slot index on a rejected submission. */
    if (state.BuffersQueued >= SLOT_COUNT ||
        submitted - state.SamplesPlayed * 4 + bytes > BUFSIZE)
        return 1;
    if (data) memcpy(slots[next_slot], data, bytes);
    else memset(slots[next_slot], 0, bytes);
    memset(&buffer, 0, sizeof(buffer));
    buffer.AudioBytes = bytes;
    buffer.pAudioData = slots[next_slot];
    if (xa_failed(IXAudio2SourceVoice_SubmitSourceBuffer(voice, &buffer, NULL),
                  "submit")) return 1;
    first = BUFSIZE - history_pos;
    if (first > bytes) first = bytes;
    memcpy(history + history_pos, slots[next_slot], first);
    memcpy(history, slots[next_slot] + first, bytes - first);
    history_pos = (history_pos + bytes) % BUFSIZE;
    submitted += bytes;
    next_slot = (next_slot + 1) % SLOT_COUNT;
    return 0;
}

int sound_add(short *data, int bytes)
{
    if (!voice) return -2;
    if (!data || bytes <= 0 || bytes > 65535 || (bytes & 3)) return -1;
    return enqueue(data, (unsigned)bytes);
}

static int prime(int target)
{
    while (target > 0) {
        unsigned bytes = target > SLOT_BYTES ? SLOT_BYTES : (unsigned)target;
        if (enqueue(NULL, bytes)) return -1;
        target -= bytes;
    }
    return 0;
}

int sound_start(int rate)
{
    if (voice) sound_stop();
    if (rate < XAUDIO2_MIN_SAMPLE_RATE || rate > XAUDIO2_MAX_SAMPLE_RATE) {
        sound_stop();
        return -1;
    }
    if (sound_init(rate)) return -1;
    bufrate = rate;
    memset(history, 0, sizeof(history));
    history_pos = 0;
    if (create_source() || prime(20000) ||
        xa_failed(IXAudio2SourceVoice_Start(voice, 0, XAUDIO2_COMMIT_NOW), "start")) {
        sound_stop();
        return -1;
    }
    print("sound: XAudio2 stereo PCM, %i Hz\n", rate);
    return 0;
}

int sound_resync(int target)
{
    if (!voice) return -1;
    /* Flush alone can leave the current buffer in use. Destroy before reusing
       any slots, and carry SamplesPlayed forward so sync.c sees no jump. */
    position_base = sound_position(NULL);
    IXAudio2SourceVoice_DestroyVoice(voice);
    voice = NULL;
    next_slot = 0;
    submitted = 0;
    if (target < 0) target = 0;
    if (target > BUFSIZE) target = BUFSIZE;
    target &= ~3;
    if (create_source() || prime(target) ||
        xa_failed(IXAudio2SourceVoice_Start(voice, 0, XAUDIO2_COMMIT_NOW), "resync")) {
        sound_stop();
        return -1;
    }
    return 0;
}

unsigned char wavheaderstereo[]={
0x52,0x49,0x46,0x46,0x32,0x00,0x00,0x00,
0x57,0x41,0x56,0x45,0x66,0x6D,0x74,0x20,
0x12,0x00,0x00,0x00,0x01,0x00,0x02,0x00,
0x22,0x56,0x00,0x00,0x88,0x58,0x01,0x00,
0x04,0x00,0x10,0x00,0x00,0x00,0x64,0x61,
0x74,0x61,0x00,0x00,0x00,0x00,   0,   0,
   0,   0,   0,   0,   0,   0,   0,   0,
   0,   0,   0,   0,   0,   0,   0,   0};

unsigned char wavheadermono[]={
0x52,0x49,0x46,0x46,0x32,0x00,0x00,0x00,
0x57,0x41,0x56,0x45,0x66,0x6D,0x74,0x20,
0x12,0x00,0x00,0x00,0x01,0x00,0x01,0x00,
0x22,0x56,0x00,0x00,0x2b,0xec,0x00,0x00,
0x04,0x00,0x10,0x00,0x00,0x00,0x64,0x61,
0x74,0x61,0x00,0x00,0x00,0x00,   0,   0,
   0,   0,   0,   0,   0,   0,   0,   0,
   0,   0,   0,   0,   0,   0,   0,   0};

static void wav_fixheader(FILE *f1,char *header,int stereo)
{
    int size,size1,size2,a;

    fseek(f1,0,SEEK_END);
    size=ftell(f1);
    size1=size-0x8;
    size2=size-0x8-0x2a;

    fseek(f1,0,SEEK_SET);
    fwrite(header,0x40,1,f1);

    fseek(f1,0x2a,SEEK_SET);
    fwrite(&size2,1,4,f1);

    fseek(f1,0x04,SEEK_SET);
    fwrite(&size1,1,4,f1);

    fseek(f1,0x18,SEEK_SET);
    fwrite(&bufrate,1,4,f1);

    a=bufrate*2;
    fseek(f1,0x1c,SEEK_SET);
    fwrite(&a,1,4,f1);

    fseek(f1,0,SEEK_END);
}

void sound_addwavfile(char *file,short *data,int cnt,int stereo)
{
    FILE *f1;
    static int dumpcnt=0;
    f1=fopen(file,"r+b");
    if(!f1)
    {
        f1=fopen(file,"wb");
        fwrite(wavheaderstereo,1,0x40,f1);
    }
    fseek(f1,0,SEEK_END);
    fwrite(data,1,cnt,f1);
    if(stereo) wav_fixheader(f1,wavheaderstereo,1);
    else       wav_fixheader(f1,wavheadermono,0);
    fclose(f1);

    /*
    if(dumpcnt<30000)
    {
        cnt>>=1;
        for(i=0;i<cnt;i++) if(data[i]) break;
        if(i==cnt && !dumpcnt) return;
        dumpcnt+=cnt;
        for(i=0;i<cnt;i++)
        {
            loga("\n%5i: %6i wave",dumpcnt+i,data[i]);
            printcurve(data[i],30000);
        }
    }
    */
}

void sound_debugsavebuffer(char *file)
{
    FILE *f = fopen(file, "wb");
    if (!f) return;
    fwrite(history, 1, sizeof(history), f);
    fclose(f);
    print("sound: debugsavebuffer %s\n", file);
}

