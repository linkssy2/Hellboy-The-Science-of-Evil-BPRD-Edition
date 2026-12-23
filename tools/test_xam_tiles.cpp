// From the project root, using the private disc XEX.
// clang++ -std=c++20 -march=x86-64-v2 -Isdk/runtime tools/test_xam_tiles.cpp src/common/tiles.cpp sdk/runtime/xam/achievements.cpp sdk/runtime/xex/xex.cpp sdk/runtime/xex/lzx.cpp -lole32 -lwindowscodecs -o out/test_xam_tiles.exe
#undef NDEBUG
#include <cassert>
#include <fstream>
#include "xam/xam.h"

static xex::Image image;
static uint8_t memory[0x8000];
namespace kernel {
uint8_t* g_base = memory;
const xex::Image& LoadedImage() { return image; }
const std::string& DataDir() { static const std::string dir = "out"; return dir; }
ExportFn exports[0x400]{};
void RegisterExport(Library lib, uint32_t ordinal, ExportFn fn) {
    assert(lib == Library::Xam && ordinal < std::size(exports) && !exports[ordinal]);
    exports[ordinal] = fn;
}
}
namespace mem { bool IsCommitted(uint32_t va) { return va >= 0x1000 && va < sizeof(memory); } }
namespace logx { void Write(Level, const char*, ...) {} }
namespace xam {
uint32_t Complete(uint32_t overlapped, uint32_t status, uint32_t) {
    if (!overlapped) return status;
    kernel::W32(overlapped, status);
    return kErrorIoPending;
}
}

static uint32_t call(uint32_t ordinal, std::initializer_list<uint64_t> args) {
    PPCContext ctx{};
    std::copy(args.begin(), args.end(), &ctx.r[3]);
    assert(kernel::exports[ordinal]);
    kernel::exports[ordinal](ctx, memory);
    return uint32_t(ctx.r[3]);
}

int main() {
    using namespace kernel;
    using namespace xam;
    std::ifstream file("assets/default.xex", std::ios::binary);
    std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(file)), {});
    std::string error;
    assert(!bytes.empty() && image.Load(bytes, error) && image.title_id == 0x4B4E07D3);
    constexpr uint32_t parse = 0x30A, read = 0x2F5, key = 0x1000, text = 0x1040, ids = 0x1100;
    constexpr uint32_t dst = 0x2000, pitch = 320, ov = 0x1200;
    W8(key, 4);
    W32(key + 8, 50);
    W32(key + 12, text);
    constexpr char digits[] = "4b4E07D3000000010000001F";
    for (unsigned i = 0; i < sizeof(digits); ++i) W16(text + i * 2, digits[i]);
    assert(!call(parse, {key, ids, ids + 4, ids + 8}));
    assert(R32(ids) == image.title_id && R32(ids + 4) == 1 && R32(ids + 8) == 31);
    W16(text + 46, 'Z');
    assert(!call(parse, {key, ids + 4}) && R32(ids + 4) == 1);
    W32(key + 8, 46);
    assert(call(parse, {key}) == kErrorInvalidParameter);

    std::memset(memory + dst, 0xAB, sizeof(memory) - dst);
    assert(call(read, {0, 0, 1, 0, dst, 200, 64}) == kErrorInsufficientBuffer);
    assert(call(read, {0, 0, 1, 0, dst, pitch, 48}) == kErrorInsufficientBuffer);
    assert(call(read, {0, 0, 1, 0, dst, 0xFFFFFF00, 64}) == kErrorInvalidParameter);
    assert(call(read, {0, 0, 1, 0, dst, 512, 64}) == kErrorInvalidParameter);
    assert(call(read, {0, 0, 0x100000001ull, 0, dst, pitch, 64}) == kErrorNotFound);
    assert(call(read, {2, 0, 0, 0, dst, pitch, 64, ov}) == kErrorIoPending && R32(ov) == kErrorNotFound);
    assert(R32(dst) == 0xABABABAB);
    assert(call(read, {9, R32(ids), R32(ids + 4), 0xFE, dst, pitch, 64, ov}) == kErrorIoPending && !R32(ov));
    // Sampled independently using System.Drawing on the first SPA image.
    assert(R32(dst) == 0xFFD7D7D7 && R32(dst + 31 * pitch + 31 * 4) == 0xFF582917);
    assert(R32(dst + 63 * pitch + 63 * 4) == 0xFF696969);
    for (unsigned y = 0; y < 64; ++y) assert(R32(dst + y * pitch + 256) == 0xABABABAB);
    assert(!call(read, {1, 0, 0, 0, dst, pitch, 64}));
    for (unsigned id = 1; id <= 31; ++id) assert(!call(read, {0, 0, id, 0, dst, pitch, 64}));
    std::puts("PASS XAM gamer keys, 32 SPA tiles, ARGB, pitch, bounds and completion");
}
