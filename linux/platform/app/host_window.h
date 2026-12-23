#pragma once
#include "app/host_events.h"
#include <vector>
#ifdef _WIN32
namespace app {
using HostWindow=HWND;
using HostRect=RECT;
inline uint64_t HostTicks(){return GetTickCount64();}
inline uint64_t HostThread(){return GetCurrentThreadId();}
inline HostWindow FocusedWindow(){return GetForegroundWindow();}
inline bool Minimized(HostWindow w){return IsIconic(w);}
inline bool Visible(HostWindow w){return IsWindowVisible(w);}
inline bool ClientRect(HostWindow w,HostRect* r){return GetClientRect(w,r);}
inline bool PostHostMessage(HostWindow w,uint32_t m,uintptr_t k,intptr_t f){return PostMessageW(w,m,k,f)!=FALSE;}
}
#else
#include <SDL3/SDL.h>
#include <atomic>
namespace app {
using HostWindow=SDL_Window*;
struct HostRect {int left=0,top=0,right=0,bottom=0;};
inline uint64_t HostTicks(){return SDL_GetTicks();}
inline uint64_t HostThread(){return SDL_GetCurrentThreadID();}
// Main-thread events publish these observations for guest/render-thread readers.
HostWindow FocusedWindow();
bool Minimized(HostWindow);
bool Visible(HostWindow);
bool ClientRect(HostWindow,HostRect*);
bool PostHostMessage(HostWindow,uint32_t,uintptr_t,intptr_t);
uint32_t HostKey(SDL_Keycode);
SDL_Keycode SdlKey(uint32_t);
void SetPointer(HostWindow, bool focused, bool menu, bool relative, bool closing);
void HostPresented();
void HostUiNewFrame(); // render thread: cached geometry + actual draw interval
void HostDrawableSize(int& width,int& height);
struct Mode;
Mode HostDesktop();
std::vector<Mode> HostDisplayModes(); // caller holds UiLock
}
#endif
