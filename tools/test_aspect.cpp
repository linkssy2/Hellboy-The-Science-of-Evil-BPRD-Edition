// Offline projection and final composition checks against the title's actual draw pairs.
#undef NDEBUG
#include <array>
#include <cassert>
#include <cstdio>
#include "../src/common/aspect.cpp"
#include "gpu/presentation.h"

namespace {
float display = app::kOriginalAspect;
}
namespace app {
const GameInfo kGame{.draw_placement = hellboy::DrawPlacement};
float PresentationAspect() { return display; }
float RefreshPresentationAspect() { return display; }
}
void logx::Write(Level, const char*, ...) {}

int main() {
    using enum app::DrawPlacement;
    PPCContext ctx{};
    std::array<uint8_t, 512> stack{};
    auto* base = stack.data();
    ctx.r[11] = 96;
    PPC_STF32(100, .9f);
    PPC_STF32(104, 10.f);
    PPC_STF32(108, 50000.f);
    PPC_STF32(112, app::kOriginalAspect);
    const auto before = stack;
    for (float aspect : {app::kOriginalAspect, 21.f / 9, 32.f / 9}) {
        display = aspect;
        for (uint32_t percent : {75, 100, 125, 0, 105, 112, 130}) {
            hellboy::UpdateView(percent);
            ctx.f[12] = app::kOriginalAspect;
            ctx.f[13] = 2;
            HellboyProjection(ctx, base);
            float fov = percent >= 75 && percent <= 125 && percent % 5 == 0 ? percent : 100;
            assert(ctx.f[12] == aspect && ctx.f[13] == 200.f / fov);
            assert(stack == before);
        }
    }
    hellboy::UpdateView(125);
    ctx.f[12] = 1;
    HellboyProjection(ctx, base);
    assert(ctx.f[12] == 1 && ctx.f[13] == 2);
    PPC_STF32(100, 1.04719758f);
    PPC_STF32(104, 50);
    PPC_STF32(108, 10000);
    ctx.f[12] = app::kOriginalAspect;
    HellboyProjection(ctx, base);
    assert(ctx.f[12] == app::kOriginalAspect && ctx.f[13] == 2);

    gpu::Shader vs{}, ps{};
    gpu::State state;
    state.vs = &vs;
    state.ps = &ps;
    state.regs[gpu::kRbSurfaceInfo - gpu::kRegFirst] = 0x14000500;
    gpu::DrawArgs draw;
    auto placement = [&] { return hellboy::DrawPlacement(state, draw, 1280, 720); };
    vs.hash = 0x2ca21517c2901dc5;
    ps.hash = 0x268655364ddf1f6b;
    assert(placement() == Interface);
    state.tile_target = true;
    assert(placement() == World);
    state.tile_target = false;
    assert(hellboy::DrawPlacement(state, draw, 640, 360) == World);
    state.regs[gpu::kRbColorControl - gpu::kRegFirst] = 12;
    assert(placement() == World);
    state.consts = base;
    PPC_STF32(0, 2.f / 1280);
    PPC_STF32(20, -2.f / 720);
    PPC_STF32(60, 1);
    assert(placement() == Interface);
    vs.hash = 0x40cb1e2a0e5139f7;
    ps.hash = 0x6572f941edb78911;
    assert(placement() == Interface);
    ps.hash = 0x5098a351634841b5;
    assert(placement() == Interface);
    PPC_STF32(60, 17182.3f);
    assert(placement() == World);

    gpu::Presentation presentation;
    vs.hash = 0x5e626443e16f4006;
    ps.hash = 0x6b576ee69fdced40;
    presentation.BeginFrame();
    float x = 0, width = 1280;
    struct { int left, right; } clip{128, 1152};
    presentation.PlaceDraw(state, draw, 1280, 720, x, width, clip);
    assert(x == 320 && width == 640 && clip.left == 384 && clip.right == 896);
    const auto hud = app::GuestViewport(2560, 720);
    assert(hud.x == 640 && hud.width == 1280);

    vs.hash = 0xa42b9c6092f1f262;
    ps.hash = 0x6fb161cf0f5771a6;
    gpu::StreamFetch stream{base, 0, 80, 2};
    stream.fetch.stride = 20;
    stream.fetch.format = 0xf9;
    draw.streams = &stream;
    draw.count = 4;
    draw.prim = gpu::kPrimTriangleStrip;
    assert(placement() == Interface);
    for (int i = 0; i < 4; ++i) {
        PPC_STF32(20*i, i & 1 ? 1280 : 0);
        PPC_STF32(20*i + 4, i & 2 ? 720 : 0);
    }
    assert(placement() == FullscreenVideo);
    presentation.PlaceDraw(state, draw, 1280, 720, x, width, clip);
    presentation.Frame(2560, 720, clip);
    assert(clip.left == 640 && clip.right == 1920);
    std::puts("PASS original, 21:9 and 32:9 perspective, FOV, menu and shadow guards, HUD placement and video");
}
