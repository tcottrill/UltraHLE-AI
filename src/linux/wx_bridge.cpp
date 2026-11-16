// UltraHLE keeps its emulator thread; Pet-GPT's UI-thread scheduler is not used.
extern "C" {
#include "../ultra.h"
#include "../ui.h"
#include "../bootlog.h"
#include "../zip/romzip.h"
extern char startrom[MAXFILE], startcmd[1024];
void xgl_ctx_destroy(void);
}
#include "wx_bridge.h"
#include "ui_linux.h"
#include <atomic>
#include <chrono>
#include <deque>
#include <filesystem>
#include <mutex>
#include <thread>
#include <unistd.h>
namespace {
std::mutex mutex;
std::thread worker;
struct Job { uhle::Action action; std::string argument; };
std::deque<Job> jobs;
uhle::Snapshot state;
uhle::RunIntent intent;
std::atomic<bool> pending{false};
std::string cmdline, directory;
bool loaded=false, autostart=false;
bool read_header(const std::string& path,unsigned char* header,int& size) {
    if(uhle::file_command("rom",path).empty()) return false;
    if(romzip_iszip(path.c_str())) {
        if(romzip_peek(path.c_str(),header,64,&size)) return false;
    } else {
        FILE* f=fopen(path.c_str(),"rb");if(!f) return false;
        fseek(f,0,SEEK_END);long length=ftell(f);rewind(f);
        bool ok=fread(header,1,64,f)==64;fclose(f);
        if(!ok || length<4096 || length>0x7fffffff) return false;
        size=int(length);
    }
    return size>=4096 && uhle::normalize_header(header);
}
void publish() {
    std::lock_guard<std::mutex> lock(mutex);
    state.running=intent.running(); state.loaded=loaded;
    state.sound=st.soundenable!=0; state.graphics=st.graphicsenable!=0;
    state.wireframe=showwire!=0; state.joystick=joyactive!=0;
    state.width=init.gfxwid; state.height=init.gfxhig;
}
// Adapted from picker.cpp. INI metadata shares state with the ROM loader,
// so scanning runs on the worker while emulation is stopped.
void scan(const std::string& dir) {
    std::vector<uhle::Rom> result;
    std::error_code ec;
    std::filesystem::directory_iterator files(dir, ec);
    if(ec) { ui_message("ROM folder", ("Cannot read " + dir + ": " + ec.message()).c_str());return; }
    for(const auto& file : files) {
        const std::string path=file.path().string();
        if(!uhle::rom_extension(path) || uhle::file_command("rom",path).empty()) continue;
        unsigned char header[64]; int size=0;
        if(!read_header(path,header,size)) continue;
        auto name=uhle::header_title(header);
        snprintf(romList.name,sizeof(romList.name),"%s",name.c_str());
        romList.alttitle[0]=romList.comment[0]=0;
        inifile_readtemp(romList.name);
        uhle::Rom rom;
        rom.path=path; rom.title=*romList.alttitle?romList.alttitle:name;
        rom.title.erase(0,rom.title.find_first_not_of(' '));
        if(rom.title.empty()) rom.title=file.path().filename().string();
        rom.comment=romList.comment; rom.region=uhle::region_name(header[62]);
        rom.mbit=size/131072; result.push_back(std::move(rom));
    }
    std::sort(result.begin(),result.end(),[](const auto& a,const auto& b) {
        int cmp=strcasecmp(a.title.c_str(),b.title.c_str());
        return cmp ? cmp<0 : a.path<b.path;
    });
    std::lock_guard<std::mutex> lock(mutex);
    state.roms=std::make_shared<const std::vector<uhle::Rom>>(std::move(result)); ++state.list_revision;
}
}
namespace uhle {
void initialize(const std::string& line) {
    cmdline=line; bootlog_begin(); main_startup(); init.showconsole=0;
    if(*startrom) {
        unsigned char header[64];int size=0;
        if(!read_header(startrom,header,size)) {
            ui_message("Open ROM Image","Cannot read this ROM image or its header is invalid.");
            *startrom=0;*startcmd=0;
        }
    }
    autostart=*startrom && !*startcmd;
    const char* env=getenv("ULTRAHLE_ROMS");
    directory=env && *env ? env : (*init.rompath ? init.rompath : std::string(init.rootpath)+"roms");
}
std::string rom_directory() { return directory; }
void start_worker() {
    worker=std::thread([] {
        try { main_thread(); }
        catch(const std::exception& e) { ui_message("UltraHLE",e.what()); }
        catch(const char* e) { ui_message("UltraHLE",e); }
        xgl_ctx_destroy();
        std::lock_guard<std::mutex> lock(mutex); state.done=true;
    });
}
void join_worker() { if(worker.joinable()) worker.join(); }
void request(Action action, std::string argument) {
    std::lock_guard<std::mutex> lock(mutex);
    if(state.done) return;
    jobs.push_back({action,std::move(argument)}); pending=true;
}
Snapshot snapshot() {
    std::lock_guard<std::mutex> lock(mutex);
    Snapshot copy=state; state.messages.clear(); state.visible=-1; state.fullscreen=false;
    return copy;
}
void show_game(int width,int height,bool show) {
    std::lock_guard<std::mutex> lock(mutex);
    state.visible=show?1:0;
    if(width>0 && height>0) {state.width=width;state.height=height;}
}
}
extern "C" {
const char* ui_commandline(void) { return cmdline.c_str(); }
void ui_exepath(char* out,int size) {
    const char* home=getenv("ULTRAHLE_HOME");
    if(home && *home) {snprintf(out,size,"%s/ultrahle",home);return;}
    ssize_t n=readlink("/proc/self/exe",out,size-1); if(n<0) n=0; out[n]=0;
}
void ui_statustext(int field,const char* text) {
    std::lock_guard<std::mutex> lock(mutex);
    if(field>=0 && field<7) state.status[field]=text?text:"";
}
void ui_debugline(const char* text) { if(text) fprintf(stderr,"%s\n",text); }
void ui_message(const char* title,const char* text) {
    std::lock_guard<std::mutex> lock(mutex);
    state.messages.push_back({title?title:"UltraHLE",text?text:""});
}
void ui_setemuthread(void) {}
void ui_emupriority(int) {}
void ui_wait(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
void ui_linux_emuready(void) {
    loaded=*startrom && cart.data;
    {std::lock_guard<std::mutex> lock(mutex);state.ready=true;}
    publish();
    if(autostart && loaded) uhle::request(uhle::Action::Start);
}
// Runs on the CPU thread: no cross-thread writes to legacy CPU state.
void ui_wx_check_break(void) {
    static auto since=std::chrono::steady_clock::now();
    static bool waiting=false;
    if(!pending.load()) {waiting=false;return;}
    if(!waiting) {since=std::chrono::steady_clock::now();waiting=true;}
    cpu_nicebreak();
    if(std::chrono::steady_clock::now()-since>std::chrono::milliseconds(500)) cpu_break();
}
// Called by the existing command loop when the CPU is stopped.
void ui_wx_dispatch(void) {
    using uhle::Action;
    std::deque<Job> batch;
    {std::lock_guard<std::mutex> lock(mutex);batch.swap(jobs);pending=false;}
    if(batch.empty()) return;
    bool quit=false;
    for(const auto& job:batch) {
        if(quit) break;
        try {
            if(job.action==Action::Scan) scan(job.argument);
            else if(job.action==Action::Controller) pad_enablejoy(job.argument=="1");
            else if(job.action==Action::Screenshot) main_screenshot();
            else if(job.action==Action::Repaint) wxgl_repaint();
            else if(job.action==Action::Open || job.action==Action::Command) {
                if(job.action==Action::Open) {
                    unsigned char header[64];int size=0;
                    if(!read_header(job.argument,header,size)) {
                        ui_message("Open ROM Image","Cannot read this ROM image or its header is invalid.");
                        continue;
                    }
                }
                std::string cmd=job.action==Action::Open ? uhle::file_command("rom",job.argument) : job.argument;
                if(cmd.empty() || cmd.size()>=1000) {ui_message("UltraHLE","Unsupported filename or command length.");continue;}
                main_command(const_cast<char*>("%s"),cmd.c_str());
                const char* result=main_commandreturn();
                if(main_commanderrors()>1 || strstr(result,"Error saving state") ||
                   strstr(result,"Error loading state") || strstr(result,"not compatible")) {
                    ui_message("UltraHLE",main_commandreturn());
                    if(job.action==Action::Open) {loaded=false;intent.apply(Action::Stop);}
                    continue;
                }
                if(job.action==Action::Open) loaded=true;
            }
            if((job.action==Action::Start || job.action==Action::Pause) && !loaded) continue;
            intent.apply(job.action);
            if(job.action==Action::Stop) {rdp_closedisplay();uhle::show_game(0,0,false);}
            if(job.action==Action::Quit) {exitnow();quit=true;}
        } catch(const std::exception& e) { ui_message("UltraHLE",e.what());intent.apply(Action::Stop); }
          catch(const char* e) { ui_message("UltraHLE",e);intent.apply(Action::Stop); }
    }
    st.started=intent.running(); publish();
    if(intent.running() && loaded && !quit) {
        dlist_ignoregraphics(0);
        command(const_cast<char*>("sgo"));
        if(!pending.load()) {intent.apply(Action::Stop);publish();}
    }
}
}
void ui_linux_action(int action) {
    using uhle::Action;
    switch(action) {
    case ACT_QUIT: uhle::request(Action::Stop);break;
    case ACT_START: uhle::request(Action::Start);break;
    case ACT_PAUSE: uhle::request(Action::Pause);break;
    case ACT_SAVE: uhle::request(Action::Command,"save");break;
    case ACT_LOAD: uhle::request(Action::Command,"load");break;
    case ACT_SHOT: uhle::request(Action::Screenshot);break;
    case ACT_FULL: {std::lock_guard<std::mutex> lock(mutex);state.fullscreen=true;} break;
    }
}
