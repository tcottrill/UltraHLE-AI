#pragma once
#include "frontend_model.h"
#include <array>
#include <memory>
#include <string>
#include <vector>
namespace uhle {
struct Rom { std::string path, title, region, comment; int mbit=0; };
struct Message { std::string title, text; };
struct Snapshot {
    bool ready=false, done=false, running=false, loaded=false;
    bool sound=true, graphics=true, wireframe=false, joystick=false;
    int width=640, height=480, visible=-1;
    unsigned list_revision=0;
    std::array<std::string,7> status;
    // Large ROM lists are immutable snapshots; polling never copies every row
    // or holds the worker's status lock while allocating strings.
    std::shared_ptr<const std::vector<Rom>> roms=std::make_shared<const std::vector<Rom>>();
    std::vector<Message> messages;
    bool fullscreen=false;
};
void initialize(const std::string& commandline);
void start_worker();
void join_worker();
void request(Action action, std::string argument={});
Snapshot snapshot();
std::string rom_directory();
void show_game(int width, int height, bool show);
}
// UI thread publishes native drawable identity and pixel dimensions only.
// All GL work happens on the worker, without calling wxWidgets.
void wxgl_target(unsigned long window);
void wxgl_size(int width, int height);
void wxgl_repaint(); // worker only; re-present without advancing emulation
