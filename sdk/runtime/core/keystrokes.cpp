// the game window's key messages in order for XInput's keystrokes, the oldest dropped once a title stops reading
#include "core/input.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifdef _WIN32
#include <windows.h>
#else
#include "app/host_events.h"
#include "app/host_window.h"
#endif

#include <deque>
#include <mutex>

namespace input {

namespace {

constexpr size_t kMaxKeystrokes = 32;
constexpr uint32_t kKeepKeyboardState = 0x4;  // ToUnicode leaves dead key state for the window's own WM_CHAR

std::mutex g_keys_lock;
std::deque<Keystroke> g_keys;

uint16_t Unicode(uint32_t vk, intptr_t lp) {
#ifdef _WIN32
    BYTE state[256];
    if (!GetKeyboardState(state)) return 0;
    wchar_t c[2] = {};
    UINT scan = UINT(lp >> 16) & 0xFF;
    return ToUnicode(vk, scan, state, c, 2, kKeepKeyboardState) == 1 ? uint16_t(c[0]) : 0;
#else
    auto key = app::SdlKey(vk);
    if (key >= SDLK_A && key <= SDLK_Z) {
        auto mods = SDL_GetModState();
        if (bool(mods & SDL_KMOD_SHIFT) != bool(mods & SDL_KMOD_CAPS)) key -= 'a' - 'A';
    }
    return key < 0x10000 ? uint16_t(key) : 0;
#endif
}

}  // namespace

void NoteKey(uint32_t msg, uintptr_t wp, intptr_t lp) {
    if (Captured()) {
        std::lock_guard lock(g_keys_lock);
        g_keys.clear();
        return;
    }
    bool down = msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN;
    bool up = msg == WM_KEYUP || msg == WM_SYSKEYUP;
    if (!down && !up) return;
    Keystroke k;
    k.vk = uint16_t(wp);
    k.flags = up ? kKeyUp : kKeyDown;
    if (down && (lp & (1 << 30))) k.flags |= kKeyRepeat;  // held down before this message
    if (down) k.unicode = Unicode(uint32_t(wp), lp);
    std::lock_guard lock(g_keys_lock);
    if (g_keys.size() == kMaxKeystrokes) g_keys.pop_front();
    g_keys.push_back(k);
}

bool TakeKeystroke(Keystroke& out) {
    std::lock_guard lock(g_keys_lock);
    if (Captured()) g_keys.clear();
    if (g_keys.empty()) return false;
    out = g_keys.front();
    g_keys.pop_front();
    return true;
}

}  // namespace input
