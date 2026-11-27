# Dependency setup adapted from Pet-GPT cmake/Dependencies.cmake.
# A source override is useful offline; published builds have no sibling-repo dependency.
include(FetchContent)
set(UHLE_WX_SOURCE "" CACHE PATH "Optional wxWidgets 3.3.3 source checkout")
set(wxBUILD_SHARED OFF CACHE BOOL "" FORCE)
set(wxBUILD_SAMPLES OFF CACHE BOOL "" FORCE)
set(wxBUILD_TESTS OFF CACHE BOOL "" FORCE)
set(wxBUILD_DEMOS OFF CACHE BOOL "" FORCE)
set(wxBUILD_INSTALL OFF CACHE BOOL "" FORCE)
set(wxBUILD_PRECOMP OFF CACHE BOOL "" FORCE)
foreach(feature WEBVIEW WEBREQUEST MEDIACTRL RICHTEXT STC AUI RIBBON PROPGRID SVG LIBSDL)
    set(wxUSE_${feature} OFF CACHE BOOL "" FORCE)
endforeach()
set(wxUSE_GLCANVAS ON CACHE BOOL "" FORCE)
set(wxBUILD_TOOLKIT gtk3 CACHE STRING "" FORCE)
set(wxUSE_GLCANVAS_EGL OFF CACHE BOOL "" FORCE)
set(wxUSE_GLCANVAS_GLX ON CACHE BOOL "" FORCE)
# ON: wx 3.3.3 writes wxHAVE_WAYLAND_CLIENT as 0 when off, but wayland.h
# tests it with #ifdef and includes a protocol header only made when on.
set(wxUSE_WAYLAND ON CACHE BOOL "" FORCE)
if(UHLE_WX_SOURCE)
    add_subdirectory("${UHLE_WX_SOURCE}" "${CMAKE_BINARY_DIR}/_deps/wx-build" EXCLUDE_FROM_ALL)
else()
    FetchContent_Declare(wx
        URL https://github.com/wxWidgets/wxWidgets/releases/download/v3.3.3/wxWidgets-3.3.3.tar.bz2
        URL_HASH SHA256=81b09d6dd9f1ed9301f8c55a968a488d0491f264dc2bab19a7e407ac67009482
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
    FetchContent_MakeAvailable(wx)
endif()
