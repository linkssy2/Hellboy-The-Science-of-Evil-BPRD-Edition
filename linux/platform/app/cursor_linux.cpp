#include "app/app.h"
#include "app/host_window.h"
#include <algorithm>
#include <fstream>
#include <vector>

namespace app {
namespace {
// The same multi-resolution 32-bit BGRA .cur is used by the launcher.
SDL_Cursor* LoadPointer(SDL_Window* window) {
    std::ifstream stream(ExeDir() / "linux/RightHand.cur", std::ios::binary | std::ios::ate);
    if (!stream || stream.tellg() < 22 || stream.tellg() > 1024 * 1024) return nullptr;
    std::vector<uint8_t> data(size_t(stream.tellg()));
    stream.seekg(0);
    if (!stream.read(reinterpret_cast<char*>(data.data()), data.size())) return nullptr;
    auto word = [&](size_t i) { return data[i] | int(data[i+1]) << 8; };
    auto dword = [&](size_t i) { return uint32_t(word(i)) | uint32_t(word(i+2)) << 16; };
    const int count = word(4);
    if (word(0) || word(2) != 2 || size_t(6 + count*16) > data.size()) return nullptr;
    const int target = int(32 * SDL_GetWindowDisplayScale(window));
    int best = 0;
    for (int i=6; i<6 + count*16; i+=16) {
        const int size = data[i];
        if (!size || size != data[i+1] || word(i+4) >= size || word(i+6) >= size) continue;
        const size_t offset = dword(i+12);
        if (offset + 40 + size*size*4 > data.size() || dword(offset) != 40 ||
            word(offset+14) != 32 || dword(offset+16)) continue;
        if (!best || std::abs(size-target) < std::abs(data[best]-target)) best = i;
    }
    if (!best) return nullptr;
    const int side = data[best], stride = side * 4;
    auto* pixels = data.data() + dword(best+12) + 40;
    for (int row=0; row < side / 2; ++row) {
        std::swap_ranges(pixels + row*stride, pixels + (row+1)*stride, pixels + (side-1-row)*stride);
    }
    auto* surface = SDL_CreateSurfaceFrom(side, side, SDL_PIXELFORMAT_BGRA32, pixels, stride);
    if (!surface) return nullptr;
    auto* cursor = SDL_CreateColorCursor(surface, word(best+4), word(best+6));
    SDL_DestroySurface(surface);
    return cursor;
}
}

void SetPointer(HostWindow window, bool focused, bool menu, bool relative, bool closing) {
    static SDL_Cursor* hand = nullptr;
    if (SDL_GetWindowRelativeMouseMode(window) != (focused && relative))
        SDL_SetWindowRelativeMouseMode(window, focused && relative);
    if (focused && !menu) SDL_HideCursor();
    else {
        if (focused && !hand) hand = LoadPointer(window);
        SDL_SetCursor(focused && hand ? hand : SDL_GetDefaultCursor());
        SDL_ShowCursor();
    }
    if (closing && hand) {
        SDL_DestroyCursor(hand);
        hand = nullptr;
    }
}
}
