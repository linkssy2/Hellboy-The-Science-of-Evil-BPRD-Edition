#include "common/prompts.h"
#include "common/bindings.h"
#include "gpu/texturedumper.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string_view>

namespace hellboy::prompts {
namespace {
using namespace gpu::texturedumper;
using Layout = std::array<int, bindings::kRows>;

// Navigation is fixed (input.cpp). Gameplay uses the committed bindings, never
// the editor draft. Publish through a private lock so the rendering thread
// never needs to acquire the UI lock.
constexpr Layout navigation{'W','S','A','D', 'I','K','J','L', 'Q','E',13,27,16,17,
                            'R','G','Z','C',38,40,37,39,13,'T'};
std::mutex layoutLock;
Layout pending{};
bool enabled, playing;
thread_local Layout layout{};
thread_local Layout lastGame{};
constexpr uint32_t kMenu = 1;
thread_local uint32_t generation = kMenu;
uint32_t Variant() {
    std::lock_guard lock(layoutLock);
    if (!enabled) return 0;
    layout = pending;
    if (!playing) return kMenu;
    if (generation == kMenu || lastGame != layout) {
        lastGame = layout;
        if (++generation <= kMenu) generation = kMenu + 1;
    }
    return generation;
}

// font_powderfinger.fnb gives the rectangles for the embedded pad glyphs
// in font_powderfinger_00.tex. Both Y glyphs are used. Keep the Guide logo.
struct Glyph {
    int x, y, row;
    int h = 80, w = 79;
};
constexpr Glyph glyphs[] = {
    {0,0,9,90,89}, {91,0,18}, {172,0,4}, {253,0,-1}, {334,0,13}, {415,0,0}, {496,0,19},
    {577,0,8}, {658,0,16}, {739,0,17}, {901,0,21}, {0,92,20}, {81,92,11}, {162,82,10},
    {243,82,9}, {324,82,12}, {649,82,22,64}, {730,82,23,64}, {811,82,14,54}, {892,82,15,54}
};

// Vector keycaps and compact legends adapted from the Bodycount port.
enum class Icon : uint32_t {
    Left = 1, Right = 2, Middle = 4, Side1 = 5, Side2 = 6, Backspace = 8, Tab = 9, Enter = 13,
    Shift = 16, Ctrl = 17, CapsLock = 20, Escape = 27, Space = 32,
    PageUp = 33, PageDown, End, Home, ArrowLeft, ArrowUp, ArrowRight, ArrowDown, Insert = 45
};

bool Box(float x, float y, float w, float h, float radius) {
    float a = std::max(std::abs(x) - w + radius, 0.f);
    float b = std::max(std::abs(y) - h + radius, 0.f);
    return a * a + b * b < radius * radius;
}

bool Ring(float x, float y, float inner, float outer) {
    float d = x * x + y * y;
    return inner * inner < d && d < outer * outer;
}

// Five-bit rows for the remaining legends. Use the same key face and ink
// for function keys, keypad digits and punctuation as for the original art.
bool Label(std::string_view text, float x, float y) {
    constexpr std::string_view chars = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ;=,-./\x60[\\]'<>*+";
    static constexpr uint8_t font[][7] = {
        {14,17,19,21,25,17,14}, {4,12,4,4,4,4,14}, {14,17,1,2,4,8,31}, {30,1,1,14,1,1,30},
        {2,6,10,18,31,2,2}, {31,16,16,30,1,1,30}, {14,16,16,30,17,17,14}, {31,1,2,4,8,8,8},
        {14,17,17,14,17,17,14}, {14,17,17,15,1,1,14},
        {14,17,17,31,17,17,17}, {30,17,17,30,17,17,30}, {15,16,16,16,16,16,15},
        {30,17,17,17,17,17,30}, {31,16,16,30,16,16,31}, {31,16,16,30,16,16,16},
        {15,16,16,23,17,17,15}, {17,17,17,31,17,17,17}, {31,4,4,4,4,4,31},
        {7,2,2,2,2,18,12}, {17,18,20,24,20,18,17}, {16,16,16,16,16,16,31},
        {17,27,21,21,17,17,17}, {17,25,25,21,19,19,17}, {14,17,17,17,17,17,14},
        {30,17,17,30,16,16,16}, {14,17,17,17,21,18,13}, {30,17,17,30,20,18,17},
        {15,16,16,14,1,1,30}, {31,4,4,4,4,4,4}, {17,17,17,17,17,17,14},
        {17,17,17,17,10,10,4}, {17,17,17,21,21,21,10}, {17,17,10,4,10,17,17},
        {17,17,10,4,4,4,4}, {31,1,2,4,8,16,31},
        {0,6,6,0,6,6,4}, {0,0,31,0,31,0,0}, {0,0,0,0,6,6,4}, {0,0,0,31,0,0,0},
        {0,0,0,0,0,6,6}, {1,1,2,4,8,16,16}, {8,4,2,0,0,0,0}, {14,8,8,8,8,8,14},
        {16,16,8,4,2,1,1}, {14,2,2,2,2,2,14}, {6,6,4,0,0,0,0},
        {0,2,4,8,4,2,0}, {0,8,4,2,4,8,0}, {0,21,14,31,14,21,0}, {0,4,4,31,4,4,0}
    };
    static_assert(std::size(font) == chars.size());
    const float width = float(text.size() * 6 - 1);
    const float col = x / std::min(4.f, 32.f / width) + width / 2;
    if (col < 0 || col >= width || std::abs(y) >= 10.5f) return false;
    const auto glyph = chars.find(text[int(col) / 6]);
    return glyph != chars.npos && (font[glyph][int((y + 10.5f) / 3)] & (16 >> (int(col) % 6)));
}

bool Arrow(float x, float y) {
    return (std::abs(x) < 2.7f && y > -8 && y < 12) ||
           (std::abs(x) < 11 && std::abs(y + 9 - std::abs(x)) < 3);
}

// The guest scales most keycaps down to about 24 pixels. Keep the symbols
// heavy, with generous space around the strokes.
bool Legend(Icon icon, float x, float y) {
    float u = std::abs(x), v = std::abs(y);
    switch (icon) {
        case Icon::Space:
            return u < 14 && y > -5 && y < 5 && (y > 0 || u > 9);
        case Icon::Escape:
            return (Ring(x - 2, y - 2, 7.3f, 11.4f) && (x + y > -6 || std::abs(x - y) > 10)) ||
                   (u <= 12 && v <= 12 && ((x < 0 && y < 0 && (x < -8 || y < -8)) ||
                                            (std::abs(x - y) < 3 && x + y < 5)));
        case Icon::Enter:
            return (x > 10 && x < 15 && y > -11 && y < 5) ||
                   (x > -10 && x < 15 && std::abs(y - 3) < 2.5f) ||
                   (x < -5 && std::abs(std::abs(y - 3) - x - 15) < 3 && x > -15);
        case Icon::Tab:
            return (x > 11 && x < 15 && v < 11) || (x > -15 && x < 5 && v < 2.5f) ||
                   (x > -2 && x < 9 && std::abs(x + v - 9) < 3);
        case Icon::Shift: {
            // Hollow, broad Shift symbol to distinguish it from cursor Up.
            bool outer = (u < 7 && y > 0 && y < 12) || (y < 2 && u < y + 14);
            bool inner = (u < 3.5f && y > -3 && y < 8.5f) || (y < -1.5f && u < y + 9);
            return outer && !inner;
        }
        case Icon::Ctrl: return Label("CTRL", x, y);
        case Icon::Insert: return Label("INS", x, y);
        case Icon::ArrowUp: return Arrow(x, y);
        case Icon::ArrowDown: return Arrow(x, -y);
        case Icon::ArrowLeft: return Arrow(y, x);
        case Icon::ArrowRight: return Arrow(y, -x);
        case Icon::PageUp: case Icon::PageDown: {
            float h = icon == Icon::PageUp ? y : -y;
            return (u < 11 && h > -13 && h < -9) || Arrow(x, (h - 3) * 1.3f);
        }
        case Icon::Home: case Icon::End: {
            float h = icon == Icon::Home ? x : -x;
            return (v < 11 && h > -14 && h < -10) || Arrow(y, (h - 3) * 1.3f);
        }
        case Icon::Backspace:
            return v < 10 && x > v - 15 && x < 14 &&
                   (x < v - 10 || x > 10 || v > 6 || (v < 5 && std::abs(std::abs(x - 3) - v) < 2));
        case Icon::CapsLock:
            return (u < 6 && y >= 0 && y < 5) || (y < 0 && u < y + 13) ||
                   (u < 7 && y > 8 && y < 12);
        default: break;
    }
    const auto vk = uint32_t(icon);
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) {
        const char letter = char(vk);
        return Label({&letter, 1}, x, y);
    }
    if (vk >= 96 && vk <= 111) {
        // A small grid separates the keypad from the number row.
        constexpr std::string_view pad = "0123456789*+,-./";
        if (x < -5) return x > -16 && v < 9 && (x < -12 || x > -9) && (v < 2 || v > 5);
        return Label(pad.substr(vk - 96, 1), (x - 6) * 1.1f, y);
    }
    if (vk >= 112 && vk <= 135) {
        constexpr std::string_view fn[] = {"F1","F2","F3","F4","F5","F6","F7","F8","F9","F10","F11","F12",
                                           "F13","F14","F15","F16","F17","F18","F19","F20","F21","F22","F23","F24"};
        return Label(fn[vk - 112], x, y);
    }
    if (vk >= 186 && vk <= 192) return Label(std::string_view(";=,-./\x60").substr(vk - 186, 1), x, y);
    if (vk >= 219 && vk <= 222) return Label(std::string_view("[\\]'").substr(vk - 219, 1), x, y);
    if (vk == 226) return Label("<>", x, y);
    if (!vk) return Label("-", x, y);
    if (vk == 19) return Label("PAU", x, y);
    if (vk == 44) return Label("PRT", x, y);
    if (vk == 144) return Label("NUM", x, y);
    if (vk == 145) return Label("SCR", x, y);
    constexpr char hex[] = "0123456789ABCDEF";
    const char code[] = {'V', hex[(vk >> 4) & 15], hex[vk & 15]};
    return Label({code, 3}, x, y);
}

// R8G8B8A8, little endian. Parchment, ink and a red edge.
constexpr uint32_t kInk = 0xFF151119;
constexpr uint32_t kFace = 0xFFDCF3FF;
constexpr uint32_t kAccent = 0xFF234AFF;
uint32_t Keycap(float x, float y, float w, float h, bool red, bool ink) {
    if (!Box(x, y, w, h, 6)) return 0;
    if (!Box(x, y - 1, w - 2, h - 2, 4)) return kInk;
    if (!Box(x, y + 1, w - 3, h - 5, 4)) return y > h - 5 ? 0xFF162985 : kAccent;
    if (ink) return red ? kFace : kInk;
    if (red) return 0xFF18249B;
    return y < 0 ? kFace : 0xFFB1D7ED;
}

uint32_t Button(Icon icon, float x, float y, float width) {
    float u = std::abs(x);
    if (icon == Icon::Left || icon == Icon::Right || icon == Icon::Middle ||
        icon == Icon::Side1 || icon == Icon::Side2) {
        if (icon == Icon::Side1 || icon == Icon::Side2) {
            if (Box(x + 16, y - 2, 6, 14, 4)) {
                const bool active = (y > 2) == (icon == Icon::Side1);
                if (Box(x + 16, y > 2 ? y - 8.5f : y + 4.5f, 4, 5.5f, 2))
                    return active ? kAccent : kFace;
                return kInk;
            }
        }
        if (!Box(x, y, 17, 23, 15)) return 0;
        if (!Box(x, y, 15, 21, 13)) return kInk;
        if (!Box(x, y, 12, 18, 10)) return kFace;
        if (y > -3 && y < 0) return kFace;
        if (Box(x, y + 11, 3.5f, 6, 2)) return icon == Icon::Middle ? kAccent : kFace;
        if (y < -3 && u > 4 && ((icon == Icon::Left && x < 0) || (icon == Icon::Right && x > 0)))
            return kAccent;
        return kInk;
    }
    const bool wide = icon == Icon::Tab || icon == Icon::Enter || icon == Icon::Shift ||
                      icon == Icon::CapsLock || icon == Icon::Ctrl;
    if (icon == Icon::Space) return Keycap(x, y, 23, 14, false, Legend(icon, x, y + 2));
    return Keycap(x, y, wide ? std::min(28.f, width - 1) : 21.f, 22, icon == Icon::Escape, Legend(icon, x, y + 2));
}

uint32_t Symbol(int row, float x, float y) {
    if (row == 0 || row == 4 || row < 0) {
        // Stick diagrams use the four bound directions. D-pad rows have the
        // same forward/back/left/right order as both sticks.
        if (row < 0) row = 18;
        const int column = y < 0 ? 0 : x < -8 ? -1 : x > 8 ? 1 : 0;
        row += y < 0 ? 0 : column < 0 ? 2 : column > 0 ? 3 : 1;
        x = (x - column * 16) * 2.8f;
        y = (y < 0 ? y + 8 : y - 8) * 2.8f;
        return Button(Icon(layout[row]), x, y, 22);
    }
    int key = layout[row];
    const int alt = row == 8 ? layout[24] : row == 9 ? layout[25] : row == 13 ? layout[26] : 0;
    if (alt && key) {
        if (auto sub = Button(Icon(alt), (x - 12) * 2, (y - 12) * 2, 22)) return sub;
        x = (x + 5) * 1.2f;
        y = (y + 5) * 1.2f;
    }
    return Button(Icon(key ? key : alt), x, y, 24);
}

void Paint(Level& atlas, Glyph glyph) {
    const float scale = 48.f / std::min(glyph.w, glyph.h);
    for (int j = 0; j < glyph.h; ++j) {
        for (int i = 0; i < glyph.w; ++i) {
            // Four samples per texel. Preserve straight alpha for the GUI shader.
            unsigned r = 0, g = 0, b = 0, n = 0;
            for (int s = 0; s < 4; ++s) {
                float x = i - glyph.w * .5f + ((s & 1) ? .25f : .75f);
                float y = j - glyph.h * .5f + ((s & 2) ? .25f : .75f);
                uint32_t c = Symbol(glyph.row, x * scale, y * scale);
                if (!c) continue;
                r += c & 255;
                g += (c >> 8) & 255;
                b += (c >> 16) & 255;
                n++;
            }
            uint32_t pixel = n ? ((n * 255 / 4) << 24) | (b / n << 16) | (g / n << 8) | (r / n) : 0;
            std::memcpy(&atlas.px[(glyph.y + j) * atlas.pitch + (glyph.x + i) * 4], &pixel, 4);
        }
    }
}

// A glyph can share BC3 blocks with adjacent letters. Expand once per layout
// instead of overwriting complete blocks or recompressing the rest of the font.
void Expand(const Level& top, Level& dst) {
    dst.pitch = 1024 * 4;
    dst.px.resize(dst.pitch * 512);
    for (unsigned y = 0; y < 512; y += 4) {
        for (unsigned x = 0; x < 1024; x += 4) {
            const uint8_t* block = &top.px[(y / 4) * top.pitch + x * 4];
            unsigned a[8] = {block[0], block[1], 0, 0, 0, 0, 0, 255};
            unsigned div = a[0] > a[1] ? 7 : 5;
            for (unsigned i = 1; i < div; ++i)
                a[i + 1] = ((div - i) * a[0] + i * a[1] + div / 2) / div;
            unsigned rgb[4][3]{};
            for (unsigned i = 0; i < 2; ++i) {
                unsigned v = block[8 + i * 2] | block[9 + i * 2] << 8;
                rgb[i][0] = ((v >> 11) * 255 + 15) / 31;
                rgb[i][1] = (((v >> 5) & 63) * 255 + 31) / 63;
                rgb[i][2] = ((v & 31) * 255 + 15) / 31;
            }
            for (unsigned c = 0; c < 3; ++c) {
                rgb[2][c] = (2 * rgb[0][c] + rgb[1][c] + 1) / 3;
                rgb[3][c] = (rgb[0][c] + 2 * rgb[1][c] + 1) / 3;
            }
            uint64_t alpha;
            std::memcpy(&alpha, block, 8);
            alpha >>= 16;
            for (unsigned j = 0; j < 4; ++j) {
                uint8_t* dstRow = &dst.px[(y + j) * dst.pitch + x * 4];
                for (unsigned i = 0; i < 4; ++i, alpha >>= 3) {
                    auto& pixel = rgb[(block[12 + j] >> (2 * i)) & 3];
                    for (unsigned c : pixel) *dstRow++ = uint8_t(c);
                    *dstRow++ = uint8_t(a[alpha & 7]);
                }
            }
        }
    }
}

bool Covers(const xenos::TextureFetch& t, DXGI_FORMAT format) {
    return t.width == 1024 && t.height == 512 && format == DXGI_FORMAT_BC3_UNORM;
}

bool Matches(uint64_t key) {
    // SDK hashes of the untiled level zero, for the two Xenos DXT4/5 formats.
    return key == 0x14A84962623C8B4Bull || key == 0x87707AC54B304772ull;
}

bool Generate(uint32_t variant, uint64_t key, const Level& top, Image& out) {
    if (!Matches(key) || (variant != kMenu && variant != generation)) return false;
    if (top.pitch != 4096 || top.px.size() != top.pitch * 128) return false;
    out = {DXGI_FORMAT_R8G8B8A8_UNORM, 1024, 512, {Level{}}};
    Expand(top, out.levels.front());
    for (auto glyph : glyphs) Paint(out.levels.front(), glyph);
    return true;
}
}  // namespace

void Install() {
    gpu::texturedumper::SetRuntimePack({Variant, Covers, Matches, Generate});
}

void Update(bool keyboard, bool gameplay) {
    const auto keys = keyboard && gameplay ? bindings::Snapshot() : navigation;
    std::lock_guard lock(layoutLock);
    enabled = keyboard;
    playing = gameplay;
    pending = keys;
}
}  // namespace hellboy::prompts
