#undef NDEBUG
#include <cassert>
#include <cstdio>
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include "../src/common/jump.cpp"

int main() {
    auto* base = static_cast<uint8_t*>(VirtualAlloc(nullptr, 1ull << 32, MEM_RESERVE, PAGE_NOACCESS));
    assert(base && VirtualAlloc(base + 0x82D98000, 0x1000, MEM_COMMIT, PAGE_READWRITE));
    assert(VirtualAlloc(base, 0x4000, MEM_COMMIT, PAGE_READWRITE));
    PPCContext ctx{};
    ctx.r[1] = 0x100;
    constexpr uint32_t player = 0x1000, slot = 0x800;
    ctx.r[30] = player + 1552;
    const auto skip = [&](unsigned state, float request, float swept, float gap) {
        PPC_ST32(player + 2992, state);
        PPC_STF32(ctx.r[1] + 292, request);
        PPC_STF32(ctx.r[30] + 4, swept);
        ctx.f[0] = gap;
        return HellboyJumpAscent(ctx, base);
    };
    ctx.r[31] = player;
    const auto resume = [&](unsigned state, unsigned contacts, float x=0, float y=0, float z=0) {
        PPC_ST32(player + 2992, state);
        PPC_ST32(player + 1808, contacts);
        PPC_STF32(player + 1552, x);
        PPC_STF32(player + 1556, y);
        PPC_STF32(player + 1560, z);
        return HellboyResumeWalk(ctx, base);
    };
    assert(!skip(12, 10, 10, 10));  // No player owns the sweep.
    assert(!resume(2, 0x22));
    for (unsigned i = 0; i < 2; ++i) {
        PPC_ST32(0x82D98404 + 4 * i, slot);
        PPC_ST32(slot + 48, player);
        assert(skip(12, 10, 10, 10));
        assert(!skip(12, 10, 0, 10));   // Blocked by a ceiling.
        assert(!skip(12, -1, 2, 2));    // Step up during a downward request.
        assert(!skip(12, 10, 10, 0));   // No downward correction.
        assert(!skip(2, 10, 10, 10));   // Walking.
        assert(!skip(14, 10, 10, 10));  // Landing.
        assert(resume(2, 0x22));
        assert(resume(2, 0x20));
        assert(!resume(1, 0x22));  // Idle.
        assert(!resume(12, 0x22));
        assert(!resume(2, 0x02));  // Wall without a steep probe.
        assert(!resume(2, 0x23));  // Grounded.
        assert(!resume(2, 0x22, .01f));
        assert(!resume(2, 0x22, 0, -.1f));
        assert(!resume(2, 0x20, 0, 0, 1));
        PPC_ST32(slot + 48, player + 0x1000);
        assert(!skip(12, 10, 10, 10));
        assert(!resume(2, 0x22));
        PPC_ST32(0x82D98404 + 4 * i, 0);
    }
    assert(VirtualFree(base, 0, MEM_RELEASE));
    puts("PASS player ascent, floor contact, blocked sweeps and stalled walking");
}
