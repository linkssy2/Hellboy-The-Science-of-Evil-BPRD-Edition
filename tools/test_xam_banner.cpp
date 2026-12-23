// clang++ -std=c++20 -march=x86-64-v2 -Isdk/runtime tools/test_xam_banner.cpp src/common/banner.cpp sdk/runtime/gpu/xenos_format.cpp -lgdi32 -luser32 -o out/test_xam_banner.exe
#undef NDEBUG
#include <cassert>
#include "gpu/xenos_format.h"
#include "xam/xam.h"
#include <windows.h>

namespace hellboy { HICON CopyGuideIcon(); }
namespace mem { bool IsCommitted(uint32_t a) { return a >= 0x1000 && a < 0x4000; } }
namespace kernel {
uint8_t* g_base;
ExportFn refresh;
void RegisterExport(Library lib, uint32_t ordinal, ExportFn fn) {
    assert(lib == Library::Xam && ordinal == 0x1D7 && !refresh);
    refresh = fn;
}
}

static uint32_t call(uint32_t descriptor, uint32_t pixels, uint32_t flags = 0) {
    PPCContext ctx{};
    ctx.r[3] = descriptor;
    ctx.r[4] = pixels;
    ctx.r[5] = flags;
    kernel::refresh(ctx, kernel::g_base);
    return uint32_t(ctx.r[3]);
}

static void CheckPixel(HICON icon) {
    assert(icon);
    ICONINFO info{};
    assert(GetIconInfo(icon, &info));
    HDC dc = CreateCompatibleDC(nullptr);
    BITMAPINFO bitmap{};
    bitmap.bmiHeader = {sizeof(BITMAPINFOHEADER), 32, -32, 1, 32, BI_RGB};
    uint32_t pixels[32 * 32]{};
    assert(GetDIBits(dc, info.hbmColor, 0, 32, pixels, &bitmap, DIB_RGB_COLORS) == 32);
    assert(pixels[9 * 32 + 11] == 0xFFCC8844);
    assert(!pixels[0]);
    DeleteDC(dc);
    DeleteObject(info.hbmColor);
    DeleteObject(info.hbmMask);
    DestroyIcon(icon);
}

int main() {
    using namespace kernel;
    uint8_t memory[0x4000]{};
    g_base = memory;
    constexpr uint32_t desc = 0x1000, pixels = 0x2000, fetch = desc + 16;
    assert(!hellboy::CopyGuideIcon());
    for (bool tiled : {false, true}) {
        std::memset(memory, 0, sizeof(memory));
        W32(fetch, 2 | (1 << 22) | (uint32_t(tiled) << 31));
        W32(fetch + 4, 6 | (2 << 6));  // 8888, swap bytes within each dword
        W32(fetch + 8, 31 | (31 << 13));
        W32(fetch + 12, (2 << 1) | (1 << 4) | (3 << 10));
        W32(fetch + 20, 1 << 9);
        uint32_t offset = tiled ? xenos::TiledOffset2D(11, 9, 32, 2) : 9 * 64 + 11;
        W32(pixels + offset * 4, 0xFFCC8844);
        assert(call(desc, pixels) == ERROR_SUCCESS);
        assert(call(desc, 0x3FFC) == ERROR_INVALID_PARAMETER);
        assert(call(desc, pixels, 1) == ERROR_NOT_SUPPORTED);
        W32(fetch + 4, 18);  // BC1
        assert(call(desc, pixels) == ERROR_NOT_SUPPORTED);
        auto copy = hellboy::CopyGuideIcon();
        assert(!call(0, 0) && !hellboy::CopyGuideIcon());
        CheckPixel(copy);  // failed updates retain the image, clearing keeps existing dialog copies valid
    }
    std::puts("PASS XAM banner linear and tiled decode, color, invalid updates, icon lifetime and clear");
}
