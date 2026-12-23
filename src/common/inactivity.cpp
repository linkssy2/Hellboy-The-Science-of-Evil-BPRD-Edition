#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "kernel/exports.h"

// Hellboy toggles display idle processing from its main thread around movies.
XAM_EXPORT(0x1A0, XamEnableInactivityProcessing) {
    return SetThreadExecutionState(ES_CONTINUOUS | (a[1] ? 0 : ES_DISPLAY_REQUIRED)) ? 0 : 0x80004005;
}

XAM_EXPORT(0x1A1, XamResetInactivity) {
    return SetThreadExecutionState(ES_DISPLAY_REQUIRED) ? 0 : 0x80004005;
}
