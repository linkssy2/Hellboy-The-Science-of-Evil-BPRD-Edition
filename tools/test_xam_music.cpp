// clang++ -O2 -std=c++20 -march=x86-64-v2 -Isdk/runtime tools/test_xam_music.cpp -o out/test_xam_music.exe
#undef NDEBUG
#include <cassert>
#include "xam/xam.h"

static uint8_t memory[0x3000];
namespace mem { bool IsCommitted(uint32_t va) { return va >= 0x1000 && va < sizeof(memory); } }
namespace logx { void Write(Level, const char*, ...) {} }
namespace kernel {
uint8_t* g_base = memory;
ExportFn exports[0x200]{};
void RegisterExport(Library lib, uint32_t ordinal, ExportFn fn) {
    if (ordinal == 0x1F4 || ordinal == 0x1F6 || ordinal == 0x1FC) {
        assert(lib == Library::Xam && !exports[ordinal]);
        exports[ordinal] = fn;
    }
}
ObjectRef FromHandle(uint32_t handle) { assert(!handle); return {}; }
int32_t SetEvent(Object&) { std::abort(); }
Thread* Current() { std::abort(); }
void QueueApc(Thread&, uint32_t, uint32_t, uint32_t, uint32_t) { std::abort(); }
uint32_t NewHandle(ObjectRef) { std::abort(); }
}
// Keep the registrar visible so the compiler can discard exports unrelated to music.
#include "xam/xam.cpp"

static uint64_t call(uint32_t ordinal, std::initializer_list<uint32_t> args) {
    PPCContext ctx{};
    std::copy(args.begin(), args.end(), &ctx.r[3]);
    assert(kernel::exports[ordinal]);
    kernel::exports[ordinal](ctx, memory);
    return ctx.r[3];
}

int main() {
    using namespace kernel;
    constexpr uint32_t app = 0xFA, block = 0x1000, out = 0x1100, ov = 0x1200;
    constexpr uint32_t denied = 0x80070005, invalid = 0x80070057, unsupported = 0x80070032;
    W32(block, 2);
    W32(block + 4, out);
    W32(block + 8, out + 4);
    W64(out, UINT64_MAX);
    assert(!call(0x1F4, {app, 0x70009, block, 0}) && !R32(out) && R32(out + 4) == UINT32_MAX);
    assert(!call(0x1F4, {app, 0x7001B, block, 0}) && !R64(out));
    for (unsigned msg = 0x70003; msg <= 0x70007; ++msg) {
        unsigned size = msg == 0x70004 ? 8 : 4;
        assert(!call(0x1F6, {app, msg, block, size}));
        assert(call(0x1F6, {app, msg, block, size - 1}) == invalid);
        W32(block, 0);
        assert(call(0x1F6, {app, msg, block, size}) == denied);
        W32(block, 2);
    }
    assert(call(0x1F6, {app, 0x70002, block, 12}) == invalid);
    W32(out, 1);
    assert(call(0x1F6, {app, 0x70002, block, 12}) == unsupported);
    assert(call(0x1F6, {app, 0x70056, block, 16}) == unsupported);
    assert(call(0x1F6, {app, 0x70003, UINT32_MAX, 4}) == invalid);
    assert(call(0x1F6, {app + 1, 0x70003, block, 4}) == unsupported);
    W32(block + 8, 0x2FFE);
    assert(call(0x1F4, {app, 0x7001B, block, 0}) == invalid && R32(out) == 1);
    W32(block + 4, 0);
    W32(block + 8, 1);
    assert(!call(0x1FC, {app, 0x7001A, 0, block, 12}) && R32(block) == 2);
    assert(call(0x1F6, {app, 0x70005, block, 4}) == denied);
    W32(block + 4, out);
    W32(block + 8, out + 4);
    assert(!call(0x1F4, {app, 0x7001B, block, 0}) && R64(out) == 1);
    W32(block + 4, 4);
    W32(block + 8, 0);
    W32(ov, UINT32_MAX);
    assert(call(0x1FC, {app, 0x7001A, ov, block, 12}) == xam::kErrorIoPending && !R32(ov));
    assert(!call(0x1F6, {app, 0x70003, block, 4}));
    assert(call(0x1FC, {app, 0x7001A, 0, block, 12}) == 0x8007065B);
    std::puts("PASS XMP idle, ownership, transport, unsupported playback, bounds and completion");
}
