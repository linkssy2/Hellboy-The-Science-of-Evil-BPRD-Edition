#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#ifdef _WIN32
#include <windows.h>
#else
#include "app/host_window.h"
#endif

#include "kernel/exports.h"

// Hellboy toggles display idle processing from its main thread around movies.
XAM_EXPORT(0x1A0, XamEnableInactivityProcessing) {
#ifdef _WIN32
    return SetThreadExecutionState(ES_CONTINUOUS | (a[1] ? 0 : ES_DISPLAY_REQUIRED)) ? 0 : 0x80004005;
#else
    return SDL_RunOnMainThread([](void* enable) {
        if (enable) SDL_EnableScreenSaver();
        else SDL_DisableScreenSaver();
    }, reinterpret_cast<void*>(uintptr_t(a[1])), false) ? 0 : 0x80004005;
#endif
}

XAM_EXPORT(0x1A1, XamResetInactivity) {
#ifdef _WIN32
    return SetThreadExecutionState(ES_DISPLAY_REQUIRED) ? 0 : 0x80004005;
#else
    return SDL_RunOnMainThread([](void*) {
        if (SDL_ScreenSaverEnabled()) {
            SDL_DisableScreenSaver();
            SDL_EnableScreenSaver();
        }
    }, nullptr, false) ? 0 : 0x80004005;
#endif
}
