// clang++ -std=c++20 -Isdk/runtime tools/test_audio_driver.cpp sdk/runtime/audio/render_driver.cpp -o out/test_audio_driver.exe
#include "audio/render_driver.h"
#include "kernel/kernel.h"

#include <bit>
#include <cassert>
#include <cstdio>

static uint8_t memory[0x8000];
static unsigned live_cells, mixer_requests, callbacks;
static uint32_t clients[8];
constexpr uint32_t samples = 0x2000, result = 0x80, invalid = 0x80070057;

namespace audio { void EnsureMixer() { ++mixer_requests; } }
namespace mem {
bool IsCommitted(uint32_t address) { return address < sizeof(memory); }
uint32_t AllocSystem(uint32_t size, uint32_t) {
    static uint32_t cell = 0x100;
    assert(size == 4);
    ++live_cells;
    return cell += 4;
}
void FreeSystem(uint32_t) { --live_cells; }
}
namespace kernel {
uint8_t* g_base = memory;
ExportFn exports[0x200]{};
void RegisterExport(Library lib, uint32_t ordinal, ExportFn fn) {
    assert(lib == Library::Kernel && ordinal < std::size(exports) && !exports[ordinal]);
    exports[ordinal] = fn;
}
uint32_t call(uint32_t ordinal, uint32_t first, uint32_t second = 0, float gain = 0) {
    PPCContext ctx{};
    ctx.r[3] = first;
    ctx.r[4] = second;
    ctx.f[1] = gain;
    assert(exports[ordinal]);
    exports[ordinal](ctx, g_base);
    return uint32_t(ctx.r[3]);
}
uint64_t CallGuest(PPCContext&, uint32_t fn, const uint32_t* args, size_t count) {
    assert(fn == 0x12345678 && count == 1 && args[0] >= 0x100);
    uint32_t index = R32(args[0]);
    assert(index < 2);
    ++callbacks;
    if (index == 1) assert(call(0x1F4, clients[index]) == 0); // unregister from callback
    else assert(call(0x1F5, clients[index], samples) == 0);
    return 0;
}
}

int main() {
    using namespace kernel;
    assert(call(0x1F3, 4, result) == invalid);
    W32(4, 0x12345678);
    for (uint32_t i = 0; i < 2; ++i) {
        W32(8, i);
        assert(call(0x1F3, 4, result) == 0);
        clients[i] = R32(result);
        assert(call(0x1F7, clients[i], result) == 0 && R32(result) == UINT32_MAX);
        assert(call(0x1F7, clients[i], result) == 0 && !R32(result));
    }
    assert(mixer_requests == 2 && clients[0] != clients[1] && live_cells == 2);
    assert(call(0x1F8, 31, result) == 0 && R32(result) == 0x3F800000);
    for (unsigned i = 0; i < 2; ++i) {
        assert(call(0x1F9, 30, 0, 1.5f) == 0);
        assert(call(0x1F7, clients[0], result) == 0 && R32(result) == 0x40000000);
        assert(call(0x1F7, clients[1], result) == 0 && R32(result) == 0x40000000);
    }
    assert(call(0x1F8, 30, result) == 0 && R32(result) == 0x3FC00000);
    assert(call(0x1F8, 32, result) == invalid && R32(result) == 0x3FC00000);
    assert(call(0x1F7, 0, result) == invalid && R32(result) == 0x3FC00000);

    assert(call(0x1F5, clients[0], 0x7000) == invalid);
    assert(call(0x1F5, clients[0], UINT32_MAX) == invalid);
    assert(call(0x1F5, clients[0], samples) == 0);
    assert(call(0x1FD, clients[0], result) == 0 && R32(result) == 1 && R32(result + 12) == 5);
    PPCContext ctx{};
    float mix[6 * 256]{};
    mix[5 * 6 + 2] = 0.25f;
    W32(samples + 4 * (2 * 256 + 5), std::bit_cast<uint32_t>(0.5f));
    W32(samples + 4 * 1535, std::bit_cast<uint32_t>(-0.125f));
    audio::MixRenderClients(ctx, mix);
    assert(callbacks == 2 && live_cells == 1);
    assert(mix[5 * 6 + 2] == 0.75f && mix[1535] == -0.125f);
    assert(call(0x1FD, clients[0], result) == 0);
    assert(R32(result) == 2 && R32(result + 4) == 1 && R32(result + 8) == 1 && !R32(result + 12));
    assert(call(0x1F4, clients[1]) == invalid);
    for (unsigned i = 1; i < 8; ++i) {
        assert(call(0x1F3, 4, result) == 0);
        clients[i] = R32(result);
    }
    assert(call(0x1F3, 4, result) == 0x8007000E && live_cells == 8);
    for (auto driver : clients) assert(call(0x1F4, driver) == 0);
    audio::MixRenderClients(ctx, mix);
    assert(!live_cells && callbacks == 2);
    std::puts("PASS XAudio driver callbacks, planar 5.1, queue counters, category masks, capacity and cleanup");
}
