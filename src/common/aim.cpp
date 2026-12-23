#include "input.h"
#include "bindings.h"
#include "cpu/ppc_ops.h"

namespace {
// The guest updates targeting and fires both weapons on the gameplay thread.
thread_local uint32_t mouseCamera = 0, manualShooter = 0;
thread_local uint64_t manualPoint[2];
thread_local bool cameraAdvanced = false;

hellboy::MouseAim MouseForPad(uint8_t* base, uint32_t pad) {
    if (!pad || !PPC_LD8(pad)) return {};
    return hellboy::ReadMouseAim(PPC_LD32(pad + 4));
}

// Scripted freezes skip the normal camera update, even between aim and fire.
bool ManualAim(uint8_t* base) {
    return mouseCamera && !PPC_LD8(mouseCamera + 648) && !hellboy::bindings::AutoAim();
}
}

// The HUD tests player +1972 for free aim even at dead center. Mark it
// before the game copies the input block and applies its control lockout.
void HellboyMouseTarget(PPCContext& ctx, uint8_t* base) {
    const auto input = uint32_t(ctx.r[30]);
    if (MouseForPad(base, PPC_LD32(input + 4)).active) PPC_STF32(input + 84, 1.f);
}

// The camera and weapon ray both read these offsets. The guest has already
// checked its camera freeze flag and handles invert Y after this hook.
bool HellboyMouseCamera(PPCContext& ctx, uint8_t* base) {
    const auto camera = uint32_t(ctx.r[30]);
    const auto aim = MouseForPad(base, PPC_LD32(camera + 912));
    // Don't leave a mouse offset for the stick filter to ease back to zero.
    if (!aim.active && camera != mouseCamera) return false;
    // Disposable Army fires after this camera tick but before the next
    // target update. Keep the last displayed point for that one tick.
    if (!aim.active || camera != mouseCamera || cameraAdvanced || hellboy::bindings::AutoAim())
        manualShooter = 0;
    cameraAdvanced = true;
    mouseCamera = aim.active ? camera : 0;
    PPC_STF32(camera + 652, aim.x);
    PPC_STF32(camera + 656, aim.y);
    PPC_ST8(camera + 660, aim.active);
    return aim.active;
}

// The game has stored the nearest enemy for the HUD. Normally it skips the
// free-aim raycast on a lock. Let it also resolve the first hit under the
// crosshair at player +3408, leaving both target handles intact.
bool HellboyManualRay(PPCContext& ctx, uint8_t* base) {
    const auto camera = uint32_t(ctx.r[28]);
    return camera == mouseCamera && ManualAim(base);
}

// The HUD point is only 2000 units out. Trace the same camera ray to the
// weapon's full range (822F4378) so distant impacts line up with the cross.
// Leave the HUD projection and the weapon's own muzzle obstruction test alone.
void HellboyManualRange(PPCContext& ctx, uint8_t* base) {
    if (!HellboyManualRay(ctx, base)) return;
    const auto origin = uint32_t(ctx.r[3]), end = uint32_t(ctx.r[4]);
    const auto direction = uint32_t(ctx.r[1]) + 368;
    for (unsigned i = 0; i < 12; i += 4)
        PPC_STF32(end + i, PPC_LDF32(origin + i) + PPC_LDF32(direction + i) * 10000.f);
}

// Disposable Army can move +3408 between targeting and firing. Keep the
// camera hit (or the far endpoint on a miss) before that adjustment.
void HellboyManualPoint(PPCContext& ctx, uint8_t* base) {
    if (!HellboyManualRay(ctx, base)) return;
    manualShooter = uint32_t(ctx.r[31]);
    cameraAdvanced = false;
    const auto point = (ctx.r[3] & 255) ? uint32_t(ctx.r[1]) + 656 : manualShooter + 3408;
    manualPoint[0] = PPC_LD64(point);
    manualPoint[1] = PPC_LD64(point + 8);
}

// Each of the four player fire paths passes a temporary vector at the
// caller's stack +80 in r6. Leave the player's target and HUD data alone.
void HellboyManualShot(PPCContext& ctx, uint8_t* base) {
    const auto player = uint32_t(ctx.r[4]);
    if (manualShooter && player == manualShooter && MouseForPad(base, PPC_LD32(player + 6452)).active && ManualAim(base)) {
        const auto point = uint32_t(ctx.r[6]);
        PPC_ST64(point, manualPoint[0]);
        PPC_ST64(point + 8, manualPoint[1]);
    }
}
