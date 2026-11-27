#include "ultra.h"
#include "cpujit.h"

ROMLIST romList; // the ROM browser's current entry (inifile_readtemp)

#define IFIS(x,str) if(!_memicmp(x,str,sizeof(str)-1))

#define PATCH_DONE    0
#define PATCH_RESCAN  1
#define PATCH_PATCH   2
#define PATCH_BYTE    3
#define PATCH_WORD    4

#define MAXPATCH      1024

typedef struct
{
    int    type;
    int    dma;
    dword  addr;
    dword  data;
} IniPatch;

typedef struct
{
    dword  virt;
    dword  phys;
    dword  size;
} IniMap;

static IniMap   vmmap[MAXPATCH];
static int      vmmapnum;

static IniPatch patch[MAXPATCH];
static int      patchnum;
static int      nextpatchdma;

static int      tempread;

static int      coredefault; // GUI preference, interpreter until configured

void inifile_setcoredefault(int jit)
{
    coredefault=!!jit;
}

void inifile_applycore(void)
{
    int jit=cart.cpucore ? cart.cpucore==2 : coredefault;
    if(!cpu_jit_select(jit))
    {
        cpu_jit_select(0);
        print("CPU core: Windows x64 JIT unavailable; using interpreter\n");
    }
    else print("CPU core: %s (%s)\n",cpu_jit_selected()?"experimental Windows x64 JIT":"interpreter",
               cart.cpucore?"ultra.ini":"GUI default");
}

// legacypatches: the 1999 per-game patch= lines (stubs, pokes, rescans) were
// workarounds for a far less complete emulator and now hide or break real
// fixes. They are parsed but only applied when legacypatches=1 ([default]
// sets 0, a game section may set 1). legacyforce (-1 = ini) is the
// 'legacypatches' debug command, used from the next rom load.
static int      legacypatches=1;
static int      legacyforce=-1;

void inifile_forcelegacy(int on)
{
    legacyforce=on;
}

static int legacyon(void)
{
    return(legacyforce>=0 ? legacyforce : legacypatches);
}

// osmode=auto|lle|hle: which OS mode a game runs in (lle_decide). auto lets
// the boot OS search decide; [default] or a game section may set it (Zelda
// OoT stalls after one frame in HLE). osmodeforce (-1 = ini) is the
// 'osmode' debug command, used from the next rom load.
static int      osmode=OSMODE_AUTO;
static int      osmodeforce=-1;

void inifile_forceosmode(int mode)
{
    osmodeforce=mode;
}

int inifile_forcedosmode(void)
{
    return(osmodeforce);
}

int inifile_osmode(void)
{
    return(osmodeforce>=0 ? osmodeforce : osmode);
}

int inifile_parseosmode(const char *s)
{
    if(!_strnicmp(s,"lle",3)) return(OSMODE_LLE);
    if(!_strnicmp(s,"hle",3)) return(OSMODE_HLE);
    if(!_strnicmp(s,"auto",4)) return(OSMODE_AUTO);
    return(-1);
}

// rdram=4|8: RDRAM in MB, 8 is the Expansion Pak. Only a game section sets 8
// (Majora's Mask, Donkey Kong 64 need it); games that merely support the pak
// change modes when they find it, so 4 stays the default.
static int      rdramsize=RDRAMSIZE;

int inifile_rdramsize(void)
{
    return(rdramsize);
}

// softrdp=1: raw RDP command lists (libdragon) are drawn by the software RDP
// (rdp_soft.c) into RDRAM instead of by the OpenGL renderer
static int      softrdp=0;

int inifile_softrdp(void)
{
    return(softrdp);
}

void inifile_setsoftrdp(int on) // debugger 'softrdp'
{
    if(!on!=!softrdp) softrdp_reset(); // the other renderer takes over fresh
    softrdp=on;
}

int inifile_hasrescan(void)
{
    int i;
    if(!legacyon()) return(0);
    for(i=0;i<patchnum;i++) if(patch[i].type==PATCH_RESCAN) return(1);
    return(0);
}

static void applypatch(int i)
{
    dword beg,end,d;

    // LLE OS mode runs the game's own OS: no OS routine patches or rescans,
    // only plain memory pokes
    if(st.lleos && (patch[i].type==PATCH_RESCAN || patch[i].type==PATCH_PATCH)) return;
    //print(WHITE"patch: %i,%08X,%i,%08X\n",patch[i].dma,patch[i].addr,patch[i].type,patch[i].data);
    switch(patch[i].type)
    {
    case PATCH_RESCAN:
        beg=(patch[i].addr>>8)&0x00fffe00;
        end=(patch[i].addr<<8)&0x00fffe00;
        if(patch[i].addr&1)
        {
            sym_findoscalls(beg,end-beg,0);
        }
        else
        {
            sym_findoscalls(beg,end-beg,1);
        }
        sym_addpatches();
        break;
    case PATCH_PATCH:
        d=PATCH(patch[i].data);
        mem_write32(patch[i].addr,d);
        break;
    case PATCH_WORD:
        mem_write32(patch[i].addr,patch[i].data);
        break;
    case PATCH_BYTE:
        mem_write8(patch[i].addr,patch[i].data);
        break;
    }
}

void inifile_patches(int dmanum)
{
    int i,cnt;
    if(!legacyon())
    {
        if(dmanum==0 && patchnum>0)
            print("ultra.ini: %i legacy patches ignored (legacypatches=0)\n",patchnum);
        nextpatchdma=0x7fffffff; // nothing pending
        if(dmanum!=0 || !vmmapnum) return;
    }
    if(dmanum==0)
    {
        int i,j;
        dword v,p;
        // apply memmaps
        for(j=0;j<vmmapnum;j++)
        {
            print("ultra.ini: memmap %08X <- %08X (%X)\n",
                vmmap[j].virt,
                vmmap[j].phys,
                vmmap[j].size);
            if(vmmap[j].phys>=0x10000000)
            {
                // �� MEMORY WILL BE LOST HERE, MUST ADD FREEING
                // IF ROM CHANGES OR SOMETHING!!
                char *tmpdata;
                int s;

                p=vmmap[j].phys;
                p&=0xfffffff;

                s=vmmap[j].size;
                if(p+s>cart.size) s=cart.size-p;

                print("ultra.ini: WARNING: permanent malloc for %iK\n",s/1024);
                tmpdata=malloc(s);
                memcpy(tmpdata,cart.data+p,s);

                for(i=0;i<s;i+=4096)
                {
                    v=vmmap[j].virt+i;
                    mem_mapexternal(v,MAP_RW,tmpdata+i);
                }
            }
            else
            {
                for(i=0;i<vmmap[j].size;i+=4096)
                {
                    v=vmmap[j].virt+i;
                    p=vmmap[j].phys+i;
                    mem_mapphysical(v,MAP_RW,p);
                }
            }
        }
    }
    if(!legacyon()) return; // memmaps only
    if(dmanum>=0 && dmanum<nextpatchdma)
    {
        return;
    }
    // scan for applicable patches and also set nextpatchdma
    cnt=0;
    nextpatchdma=0x7fffffff;
    for(i=0;i<patchnum;i++)
    {
        if(patch[i].type!=PATCH_DONE)
        {
            if(patch[i].dma==dmanum)
            {
                // do the patch
                cnt++;
                applypatch(i);
                if(dmanum!=-1) patch[i].type=PATCH_DONE;
            }
            else
            {
                if(patch[i].dma>dmanum && patch[i].dma<nextpatchdma)
                {
                    nextpatchdma=patch[i].dma;
                }
            }
        }
    }
    if(cnt>0 && dmanum!=-1)
    {
        print("ultra.ini: applied %i patches (dma %i)\n",cnt,dmanum);
    }
}

// The most complex command is patch. It is used to patch the memory
// image. The syntax is:
//
// patch=when,addr,data
//
// when is number of DMA transfer after which patch is applioed.
// 0=just after image loaded, -1=every frame
//
// addr is memory address
//
// data may be:
// 'rescan'  = causes os routine rescanning
//             addr=AAAABBBB where start=00AAAA00 and end=00BBBB00
// 'patch #' = patch.c patched routine
// 'byte #'  = byte (8bit)
// 'word #'  = word (32bit)
//
// write is only done if olddata=always or the memlocation has olddata

void inifile_command(char *cmd)
{
    char *param;

    // extract param part (after '=')
    param=cmd;
    while(*param && *param!='=') param++;
    if(*param) param++;

    IFIS(cmd,"reset")
    {
        nextpatchdma=0;
        patchnum=0;
        vmmapnum=0;
        legacypatches=1;
        osmode=OSMODE_AUTO;
        rdramsize=RDRAMSIZE;
        softrdp=0;
        cart.cpucore=0;
        cart.cpuslice=0;
        cart.hostpaced=0;
    }
    else IFIS(cmd,"rdram")
    {
        int m=atoi(param);
        if(m==4) rdramsize=RDRAMSIZE;
        else if(m==8) rdramsize=RDRAMSIZE_PAK;
        else print("ultra.ini: rdram=%s? (4 or 8)\n",param);
    }
    else IFIS(cmd,"legacypatches")
    {
        legacypatches=atoi(param);
    }
    else IFIS(cmd,"softrdp")
    {
        softrdp=atoi(param);
    }
    else IFIS(cmd,"osmode")
    {
        int m=inifile_parseosmode(param);
        if(m<0) print("ultra.ini: osmode=%s? (auto, lle or hle)\n",param);
        else osmode=m;
    }
    else IFIS(cmd,"print")
    {
        if(!tempread) print("ultra.ini: "NORMAL"%s\n",param);
    }
    else IFIS(cmd,"bootloader")
    {
        cart.bootloader=1;
    }
    else IFIS(cmd,"fbwrite")
    {
        cart.fbwrite=atoi(param);
    }
    else IFIS(cmd,"depthwrite")
    {
        cart.depthwrite=atoi(param);
    }
    else IFIS(cmd,"keepframe")
    {
        cart.keepframe=atoi(param);
    }
    else IFIS(cmd,"musyxhle")
    {
        cart.musyxhle=atoi(param);
    }
    else IFIS(cmd,"rspgfx")
    {
        cart.rspgfx=atoi(param);
    }
    else IFIS(cmd,"rdptime")
    {
        cart.rdptime=atoi(param);
    }
    // (keys match by prefix: rdpscaleif has to be tested before rdpscale)
    else IFIS(cmd,"rdpscaleif")
    {
        // *** HACK *** on top of the rdpscale hack: a peek at one game's own
        // variable decides when the fudge factor counts (rdp.c gfx_rdpscale)
        unsigned a=0,v=0;
        if(sscanf(param,"%x:%x",&a,&v)==2) { cart.rdpscaleif[0]=a; cart.rdpscaleif[1]=v; }
        else print("ultra.ini: rdpscaleif=%s? (ADDR:VALUE, hex)\n",param);
    }
    else IFIS(cmd,"rdpscale")
    {
        // *** HACK ***: a fudge factor, see gfx_rdpscale in rdp.c
        cart.rdpscale=atoi(param);
    }
    else IFIS(cmd,"rsptime")
    {
        cart.rsptime=atoi(param);
    }
    else IFIS(cmd,"rspaudio")
    {
        cart.rspaudio=atoi(param);
    }
    else IFIS(cmd,"vifb")
    {
        cart.vifb=atoi(param);
    }
    else IFIS(cmd,"countperop")
    {
        cart.countperop=atoi(param);
    }
    else IFIS(cmd,"dcache")
    {
        cart.dcache=atoi(param);
    }
    else IFIS(cmd,"cpuslice")
    {
        cart.cpuslice=atoi(param);
    }
    else IFIS(cmd,"cpucore")
    {
        if(!_stricmp(param,"default")) cart.cpucore=0;
        else if(!_stricmp(param,"interpreter")) cart.cpucore=1;
        else if(!_stricmp(param,"jit")) cart.cpucore=2;
        else if(!tempread) print("ultra.ini: cpucore=%s? (default, interpreter or jit)\n",param);
    }
    else IFIS(cmd,"countrate")
    {
        cart.countrate=atoi(param);
    }
    else IFIS(cmd,"hostpaced")
    {
        cart.hostpaced=atoi(param);
    }
    else IFIS(cmd,"gfxtime")
    {
        cart.gfxtime=atoi(param);
    }
    else IFIS(cmd,"eeprom")
    {
        cart.eeprom16k=(atoi(param)==16);
    }
    else IFIS(cmd,"pak")
    { // controller accessory: memory (Controller Pak), rumble or none
        if(!_stricmp(param,"rumble")) cart.pak=PAK_RUMBLE;
        else if(!_stricmp(param,"none")) cart.pak=PAK_NONE;
        else if(!_stricmp(param,"memory")) cart.pak=PAK_MEMORY;
        else if(!_stricmp(param,"controller")) cart.pak=PAK_CONTROLLER;
        else print("ultra.ini: pak=%s? (memory, controller, rumble or none)\n",param);
    }
    else IFIS(cmd,"savepath")
    {
        strncpy(init.savepath,param,MAXFILE-1);
        fixpath(init.savepath,0);
    }
    else IFIS(cmd,"rompath")
    {
        strncpy(init.rompath,param,MAXFILE-1);
        fixpath(init.rompath,0);
    }
    else IFIS(cmd,"resolution")
    {
        sscanf(param,"%i,%i",&init.gfxwid,&init.gfxhig);
        if(init.gfxwid<320) init.gfxwid=320;
        if(init.gfxhig<240) init.gfxhig=240;
    }
    else IFIS(cmd,"viewport")
    {
        sscanf(param,"%i,%i",&init.viewportwid,&init.viewporthig);
    }
    else IFIS(cmd,"sound")
    {
        int i=atoi(param);
        st.soundenable=i;
    }
    else IFIS(cmd,"optimize")
    {
        int i=atoi(param);
        st.optimize=i;
    }
    else IFIS(cmd,"directsp")
    {
        int i=atoi(param);
        st.memiosp=i;
    }
    else IFIS(cmd,"osrange")
    {
        dword beg,end;
        sscanf(param,"%X,%X",&beg,&end);
        cart.osrangestart=beg;
        cart.osrangeend=end;
    }
    else IFIS(cmd,"mapmem")
    {
        dword to,phys,size;
        sscanf(param,"%X,%X,%X",&to,&phys,&size);
        vmmap[vmmapnum].phys=phys;
        vmmap[vmmapnum].virt=to;
        vmmap[vmmapnum].size=size;
        vmmapnum++;
    }
    else IFIS(cmd,"patch")
    {
        int   dma;
        dword addr;
        char  patchtype[64];
        dword data;
        int   type;

        *patchtype=0;
        data=0;
        sscanf(param,"%i,%X,%s %i",&dma,&addr,patchtype,&data);

        type=PATCH_DONE;
        IFIS(patchtype,"rescan") type=PATCH_RESCAN;
        IFIS(patchtype,"byte")   type=PATCH_BYTE;
        IFIS(patchtype,"word")   type=PATCH_WORD;
        IFIS(patchtype,"patch")  type=PATCH_PATCH;

        if(type==PATCH_DONE)
        {
            print("ultra.ini: Unrecognized patch '%s'\n",patchtype);
            return;
        }
        if(patchnum<MAXPATCH)
        {
            patch[patchnum].type=type;
            patch[patchnum].dma =dma;
            patch[patchnum].addr=addr;
            patch[patchnum].data=data;
            patchnum++;
        }
    }
    // GH - Added
    else IFIS(cmd,"comment")
    {
        strncpy(romList.comment,param,MAX_PATH);
    }
    else IFIS(cmd,"alttitle")
    {
        strncpy(romList.alttitle,param,MAX_PATH);
    }
}

// The ROM header name is Shift-JIS: Japanese titles use half-width
// katakana, one byte each (0xA1-0xDF). ULTRA.INI names those sections in
// UTF-8 (U+FF61-U+FF9F), which any editor keeps; raw Shift-JIS bytes were
// invalid UTF-8 and editors turned them into spaces, so the sections no
// longer matched. Any other byte over 0x7F (StarCraft 64 beta's header is
// junk) becomes the Latin-1 character of that value, so the whole ini is
// valid UTF-8.
static void inifile_sjistoutf8(const char *src,char *dst,int size)
{
    const unsigned char *s=(const unsigned char *)src;
    int n=0;
    for(;*s && n<size-4;s++)
    {
        if(*s>=0xA1 && *s<=0xDF)
        {
            unsigned c=0xFF61+(*s-0xA1);
            dst[n++]=(char)0xEF;
            dst[n++]=(char)(0x80|((c>>6)&0x3F));
            dst[n++]=(char)(0x80|(c&0x3F));
        }
        else if(*s>=0x80)
        {
            dst[n++]=(char)(0xC0|(*s>>6));
            dst[n++]=(char)(0x80|(*s&0x3F));
        }
        else dst[n++]=(char)*s;
    }
    dst[n]=0;
}

// reads global settings from ini file,
// then adds cart specific settings (if cartname!=NULL)
void inifile_read(char *cartnamep)
{
    FILE *f1;
    char  sectionorg[128];
    char  section[128];
    char  cartname[128]; // the header name in UTF-8 (inifile_sjistoutf8)
    char  cartraw[64];   // as in the header: older ini files used these bytes
    char  line[256];
    char  inifile[MAXFILE];
    char *p;
    int   i;
    int   sectionok;
    int   pass,bestlen=0;

    strncpy(cartraw,cartnamep,sizeof(cartraw)-1);
    cartraw[sizeof(cartraw)-1]=0;
    _strlwr(cartraw);
    inifile_sjistoutf8(cartraw,cartname,sizeof(cartname));

    strcpy(inifile,init.rootpath);
    strcat(inifile,"ultra.ini");
    f1=fopen(inifile,"rt");
    if(!f1)
    {
        exception("%s not found.",inifile);
        return;
    }

    inifile_command("reset");

    // Two passes. Sections match when their name is a substring of the cart
    // name, so a series name ("[Turok]", "[BATTLETANX]") also matches the
    // sequels. Pass 0 finds the most specific match (longest name, trailing
    // spaces ignored); pass 1 applies [default] plus the matching section(s)
    // of that length, so a sequel no longer gets the first game's patches.
    // Equal-length matches (duplicate entries) are all applied, as before.
    for(pass=0;pass<2;pass++)
    {
    rewind(f1);
    sectionok=0;
    while(!feof(f1))
    {
        *line=0;
        fgets(line,255,f1);

        // remove enter at end; a CRLF ini keeps its '\r' outside Windows
        // text mode (Linux picker showed alttitle= names ending in '?')
        i=strlen(line);
        while(i>0 && (line[i-1]=='\n' || line[i-1]=='\r')) line[--i]=0;

        // remove comment
        p=line;
        while(*p)
        {
            if(p[0]=='/' && p[1]=='/')
            {
                p[0]=0;
                break;
            }
            p++;
        }

        // skip starting space
        p=line;
        while(*p<=' ' && *p) p++;

        // empty line
        if(!*p) continue;

        if(*p=='[')
        {
            p++;
            for(i=0;i<(int)sizeof(section)-1;i++)
            {
                if(*p==']' || !*p) break;
                section[i]=*p++;
            }
            section[i]=0;
            strcpy(sectionorg,section);
            _strlwr(section);

            sectionok=0;
            if(!_stricmp(section,"default"))
            {
                // always read defaults
                sectionok=1;
            }
            else
            {
                // is the section name a substring of cart name? Names that
                // are only spaces (Japanese titles lost in re-encoding, e.g.
                // "[ ]") would match nearly every game, so skip them.
                char *q=section;
                int   len=strlen(section);
                while(*q==' ') q++;
                while(len>0 && section[len-1]==' ') len--;
                if(*q && (strstr(cartname,section) || strstr(cartraw,section)))
                {
                    if(pass==0)
                    {
                        if(len>bestlen) bestlen=len;
                    }
                    else if(len==bestlen) sectionok=1;
                }
            }
            if(sectionok && pass==1)
            {
                if(!tempread) print("ultra.ini: reading [%s]\n",sectionorg);
            }
        }

        // skip line if not in a section we are handling (pass 0 only scans)
        if(!sectionok || pass==0) continue;

        inifile_command(line);
    }
    }
    fclose(f1);
}

void inifile_readtemp(char *cartnamep)
{
    Cart bak;

    // backup Cart data
    memcpy(&bak,&cart,sizeof(cart));
    tempread=1;

    inifile_read(cartnamep);

    // restore Cart data
    memcpy(&cart,&bak,sizeof(cart));
    tempread=0;
}
