# UltraHLE for Linux (SteamOS). Windows builds with Scripts/UltraHLE.sln.
#
#   cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
#   cmake --build build
#
# Scripts/linux/build.sh does this in WSL, off /mnt/c. The core is the same
# source the Windows build uses; src/linux/ is the Linux front end, partly
# using wxWidgets windows plus AAE's GLX, PulseAudio and evdev support.

cmake_minimum_required(VERSION 3.24)
project(UltraHLE C CXX)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_EXTENSIONS ON)        # gnu11
set(CMAKE_CXX_STANDARD 17)

# The emulator core, as in the Windows project (x64: no recompiler).
set(UHLE_CORE
    src/boot.c src/cart.c src/cmd.cpp src/cpu.c src/cpuc.c src/cpucache.c
    src/cpustub.c src/debugui.c src/disasm.c src/disasm86.c src/dlist.c
    src/flash.c src/hw.c src/inifile.c src/lle.c src/log.c src/main.c
    src/mem.c src/musyx.c src/os.c src/pad.c src/patch.c src/pif.c src/rdp.c
    src/rdp_soft.c src/rsp.c src/rsp_cxd4.c src/slist.c src/sym.c src/sync.c
    src/timer.c src/zlist.c
    src/xgl/xgl_fbo.c src/xgl/xgl_geom.c src/xgl/xgl_main.c
    src/xgl/xgl_shader.c src/xgl/xgl_state.c src/xgl/xgl_tex.c
    src/zip/miniz.c src/zip/romzip.c
)

# Linux front end: what the Windows GUI provides there (ui.h, console.h,
# sound.h, padin.h, xgl_ctx_*, bootlog.h)
set(UHLE_LINUX
    src/linux/bootlog_linux.c src/linux/console_linux.c
    src/linux/sound_pulse.c src/linux/pad_evdev.cpp
    src/linux/wx_main.cpp src/linux/wx_bridge.cpp src/linux/xgl_wx.cpp
    src/linux/aae/evdev_device.cpp src/linux/aae/evdev_joystick.cpp
    src/linux/aae/pad_map.cpp src/linux/aae/sys_gl_glx.cpp)
include(cmake/WxWidgets.cmake)

set(UHLE_FONT_CORE src/linux/font/winfont_impl.cpp)
set(UHLE_FONT_GL src/linux/font/winfont_backend_gl.cpp)
add_executable(ultrahle ${UHLE_CORE} ${UHLE_LINUX})

target_include_directories(ultrahle PRIVATE src src/xgl src/linux src/linux/aae src/linux/font)
target_compile_definitions(ultrahle PRIVATE
    UHLE_WX_FRONTEND=1
    $<$<CONFIG:Release>:RELEASE=1 NDEBUG>)

# MSVC semantics the core was written against: no strict aliasing (structs
# are read through dword pointers), wrapping signed overflow, and common
# tentative definitions (some headers define globals).
target_compile_options(ultrahle PRIVATE
    -msse4.1 -fno-strict-aliasing -fwrapv -w
    $<$<COMPILE_LANGUAGE:C>:-fcommon>)

# K&R style source (implicit int)
set_source_files_properties(src/disasm86.c PROPERTIES COMPILE_OPTIONS -std=gnu89)
# the R4300 FPU changes the host rounding mode (fenv_access on MSVC)
set_source_files_properties(src/cpuc.c PROPERTIES COMPILE_OPTIONS -frounding-math)

find_package(OpenGL REQUIRED)
find_package(GLEW REQUIRED)
find_package(X11 REQUIRED)
find_package(Threads REQUIRED)
find_library(PULSE_SIMPLE pulse-simple REQUIRED)
find_library(PULSE pulse REQUIRED)
find_path(PULSE_INCLUDE pulse/simple.h REQUIRED)
target_include_directories(ultrahle PRIVATE ${PULSE_INCLUDE})

target_link_libraries(ultrahle PRIVATE
    wx::core wx::base wx::gl
    GLEW::GLEW OpenGL::GL X11::X11 Threads::Threads
    ${PULSE_SIMPLE} ${PULSE} ${CMAKE_DL_LIBS} m)

# next to ULTRA.INI, as on Windows
set_target_properties(ultrahle PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_SOURCE_DIR}/Build/linux)

# Read-only UI assets live beside the executable, independently of ULTRAHLE_HOME.
# Outputs and dependencies make an updated font/license propagate on the next build.
set(UHLE_FONT_ASSET_DIR "${CMAKE_SOURCE_DIR}/Build/linux/assets/fonts")
add_custom_command(
    OUTPUT "${UHLE_FONT_ASSET_DIR}/ui.ttf" "${UHLE_FONT_ASSET_DIR}/LICENSE.txt"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${UHLE_FONT_ASSET_DIR}"
    COMMAND ${CMAKE_COMMAND} -E copy
        "${CMAKE_SOURCE_DIR}/assets/fonts/ui.ttf" "${UHLE_FONT_ASSET_DIR}/ui.ttf"
    COMMAND ${CMAKE_COMMAND} -E copy
        "${CMAKE_SOURCE_DIR}/assets/fonts/LICENSE.txt" "${UHLE_FONT_ASSET_DIR}/LICENSE.txt"
    DEPENDS "${CMAKE_SOURCE_DIR}/assets/fonts/ui.ttf"
        "${CMAKE_SOURCE_DIR}/assets/fonts/LICENSE.txt"
    COMMENT "Staging bundled UI font and license"
    VERBATIM)
add_custom_target(ultrahle_font_assets
    DEPENDS "${UHLE_FONT_ASSET_DIR}/ui.ttf" "${UHLE_FONT_ASSET_DIR}/LICENSE.txt")
add_dependencies(ultrahle ultrahle_font_assets)

include(CTest)
if(BUILD_TESTING)
    add_executable(frontend_model_test tests/linux/frontend_model_test.cpp)
    target_include_directories(frontend_model_test PRIVATE src/linux)
    target_compile_options(frontend_model_test PRIVATE -UNDEBUG)
    add_test(NAME frontend_model_test COMMAND frontend_model_test)
    add_executable(wx_keys_test tests/linux/wx_keys_test.cpp)
    target_include_directories(wx_keys_test PRIVATE src/linux)
    target_link_libraries(wx_keys_test PRIVATE wx::base)
    target_compile_options(wx_keys_test PRIVATE -UNDEBUG)
    add_test(NAME wx_keys_test COMMAND wx_keys_test)
endif()

# Focused checks build only when requested; their binaries stay in the build tree.
option(UHLE_FONT_TESTS "Build Linux winfont CPU, picker text and GL checks" OFF)
if(UHLE_FONT_TESTS)
    enable_testing()
    add_executable(winfont_core_test tests/linux/winfont_core_test.cpp ${UHLE_FONT_CORE})
    target_include_directories(winfont_core_test PRIVATE src/linux/font src/linux)
    add_test(NAME winfont_core_test COMMAND winfont_core_test "${CMAKE_SOURCE_DIR}/assets/fonts/ui.ttf")

    add_executable(picker_text_test tests/linux/picker_text_test.cpp)
    target_include_directories(picker_text_test PRIVATE src/linux src/linux/font)
    add_test(NAME picker_text_test COMMAND picker_text_test)

    add_executable(winfont_gl_test tests/linux/winfont_gl_test.cpp ${UHLE_FONT_CORE} ${UHLE_FONT_GL})
    target_include_directories(winfont_gl_test PRIVATE src/linux/font src/linux src/linux/aae)
    target_link_libraries(winfont_gl_test PRIVATE GLEW::GLEW OpenGL::GL X11::X11)
    add_test(NAME winfont_gl_test COMMAND winfont_gl_test "${CMAKE_SOURCE_DIR}/assets/fonts/ui.ttf")
    set_tests_properties(winfont_gl_test PROPERTIES SKIP_RETURN_CODE 77)
endif()
