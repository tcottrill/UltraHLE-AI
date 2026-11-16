#pragma once
#include <algorithm>
#include <cctype>
#include <string>
namespace uhle {
enum class Action { Command, Start, Stop, Pause, Open, Quit, Screenshot, Scan, Controller, Repaint };
class RunIntent {
    bool run_ = false, quit_ = false;
public:
    void apply(Action a) {
        if (a == Action::Quit) { quit_ = true; run_ = false; }
        if (quit_) return;
        if (a == Action::Start || a == Action::Open) run_ = true;
        if (a == Action::Stop) run_ = false;
        if (a == Action::Pause) run_ = !run_;
    }
    bool running() const { return run_ && !quit_; }
};
// The legacy ROM metadata and loader still have 260-byte path buffers.
// The command parser splits ';' even in quotes: reject unrepresentable paths.
inline std::string file_command(const std::string& verb, const std::string& path) {
    if (path.empty() || path.size() >= 256 || path.find_first_of("\";\r\n") != std::string::npos) return {};
    return verb + " \"" + path + "\"";
}
inline bool rom_extension(std::string path) {
    auto dot = path.find_last_of('.');
    if (dot == std::string::npos) return false;
    path = path.substr(dot);
    for (char& c : path) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return path==".z64" || path==".v64" || path==".n64" || path==".rom" ||
           path==".bin" || path==".u64" || path==".mov" || path==".zip";
}
inline bool normalize_header(unsigned char* h) {
    if (h[0]==0x37) for(int i=0;i<64;i+=2) std::swap(h[i],h[i+1]);
    else if(h[0]==0x40) for(int i=0;i<64;i+=4) {
        std::swap(h[i],h[i+3]); std::swap(h[i+1],h[i+2]);
    }
    return h[0]==0x80 && h[1]==0x37 && h[2]==0x12 && h[3]==0x40;
}
inline std::string header_title(const unsigned char* h) {
    std::string s;
    for (int i=32;i<52;++i) s += h[i]>=32 && h[i]<127 ? char(h[i]) : ' ';
    auto last=s.find_last_not_of(' ');
    return last==std::string::npos ? "" : s.substr(0,last+1);
}
inline std::string region_name(int c) {
    switch(c) { case 'D': return "Germany"; case 'E': return "USA";
    case 'J': return "Japan"; case 'P': return "Europe"; case 'U': return "Australia"; }
    return "";
}
}
