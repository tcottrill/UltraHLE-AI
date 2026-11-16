// The wx GUI creates the canvas; the worker owns a separate X connection and
// all context operations. No wx/GTK calls are made from the renderer thread.
#include "aae/sys_gl.h"
#include <X11/Xlib.h>
#include <atomic>
#include <chrono>
#include <thread>
#include "wx_bridge.h"
extern "C" {
#include "../xgl/xgl_internal.h"
#include "../ui.h"
}
namespace {
unsigned long target=0;
Display* display=nullptr;
std::atomic<int> pixelWidth{640},pixelHeight{480};
auto timebase=std::chrono::steady_clock::now();
}
void wxgl_target(unsigned long window) {target=window;}
void wxgl_size(int width,int height) {pixelWidth=width;pixelHeight=height;}
void wxgl_repaint() {
    if(!xg.open || !sys_gl_context_current()) return;
    xgl_fbo_present();glchain_swap_buffers();xgl_fbo_bind();x_reset();
}
extern "C" {
void xgl_createwindow(void*,void*) {}
void* xgl_window(void) {return reinterpret_cast<void*>(target);}
void xgl_showwindow(int width,int height,int show) {uhle::show_game(width,height,show!=0);}
void x_timereset(void) {timebase=std::chrono::steady_clock::now();}
int x_timeus(void) {return static_cast<int>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now()-timebase).count());}
void x_sleep(int ms) {if(ms>0) std::this_thread::sleep_for(std::chrono::milliseconds(ms));else std::this_thread::yield();}
void xgl_ctx_error(const char* message) {ui_message("OpenGL",message);}
int xgl_ctx_create(void) {
    display=XOpenDisplay(nullptr);
    if(!display || !sys_gl_adopt_x11_target(display,target)) return 0;
    return InitOpenGLContext(false,false,true)?1:0;
}
void xgl_ctx_destroy(void) {
    if(display) {DeleteGLContext();XCloseDisplay(display);display=nullptr;}
}
void xgl_ctx_vsync(int on) {glchain_set_vsync(on!=0);}
void xgl_ctx_swap(void) {glchain_swap_buffers();}
int xgl_ctx_current(void) {return sys_gl_context_current()?1:0;}
void xgl_ctx_size(int* width,int* height) {*width=pixelWidth.load();*height=pixelHeight.load();}
}
