#pragma once
#include <wx/defs.h>
// Translate wx's portable identities into the existing Windows-VK pad API,
// as Pet-GPT's keyboard_input.cpp does for its saved keyboard mappings.
inline int wx_pad_key(int key) {
    if(key>='a' && key<='z') return key-'a'+'A';
    if(key>='A' && key<='Z') return key;
    switch(key) {
    case WXK_SHIFT:return 0x10; case WXK_CONTROL:return 0x11;
    case WXK_PAGEUP:return 0x21; case WXK_PAGEDOWN:return 0x22;
    case WXK_END:return 0x23; case WXK_HOME:return 0x24;
    case WXK_LEFT:return 0x25; case WXK_UP:return 0x26;
    case WXK_RIGHT:return 0x27; case WXK_DOWN:return 0x28;
    }
    return 0;
}
void pad_linux_virtual_key(int key,bool down);
void pad_linux_releaseall();
