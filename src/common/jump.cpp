#include "cpu/ppc_ops.h"

static bool IsPlayer(uint8_t* base, uint32_t actor) {
    if (!actor) return false;
    for (uint32_t i = 0; i < 2; ++i) {
        const auto slot = PPC_LD32(0x82D98404 + 4 * i);
        if (slot && PPC_LD32(slot + 48) == actor) return true;
    }
    return false;
}

// 823A0648 keeps the requested step at sp+288 and the swept result in r30.
// Only skip the downward ground correction. A blocked upward sweep, ordinary
// step up a slope, landing, or non-player move still uses the guest path.
bool HellboyJumpAscent(PPCContext& ctx, uint8_t* base) {
    const auto result = uint32_t(ctx.r[30]);
    if (!(ctx.f[0] > 0 && PPC_LDF32(ctx.r[1] + 292) > 0 && PPC_LDF32(result + 4) > 0))
        return false;

    // Controller at actor+1504, result at controller+48. State 12 is jump ascent.
    const auto actor = result - 1552;
    return IsPlayer(base, actor) && PPC_LD32(actor + 2992) == 12;
}

// A blocked sweep writes zero velocity back to the controller. Without a
// walkable floor, 821671F4 then skips all new walking input indefinitely.
// Allow the guest to calculate a new horizontal step and sweep it normally.
bool HellboyResumeWalk(PPCContext& ctx, uint8_t* base) {
    const auto actor = uint32_t(ctx.r[31]);
    const auto contact = PPC_LD32(actor + 1808);
    if (contact != 0x20 && contact != 0x22) return false; // Steep probe, optional side hit.
    return PPC_LD32(actor + 2992) == 2 && IsPlayer(base, actor) &&
           PPC_LDF32(actor + 1552) == 0 && PPC_LDF32(actor + 1556) == 0 &&
           PPC_LDF32(actor + 1560) == 0;
}
