#include "aspect.h"
#include "core/log.h"
#include "cpu/ppc_ops.h"
#include "gpu/shader_object.h"
#include "gpu/state.h"

#include <atomic>
#include <cstdlib>

namespace {
std::atomic<uint32_t> viewPercent{100};

// MKVideo uses this strip for the 720p movie. Preserve the scene outside
// any inset clip (e.g. an extras preview).
bool Movie(const gpu::DrawArgs& draw) {
    if (draw.prim != gpu::kPrimTriangleStrip || draw.count != 4 || !draw.streams ||
        draw.start || draw.base_vertex || draw.indices) return false;
    const auto& pos = draw.streams[0];
    if (!pos.data || pos.first || pos.size != 80 || pos.endian != 2 ||
        pos.fetch.address || pos.fetch.stride != 20 || pos.fetch.format != 0xf9) return false;
    unsigned corners = 0;
    for (unsigned i = 0; i < 4; ++i) {
        const auto* p = pos.data + i * 20;
        const float x = ppc_ldf32(p), y = ppc_ldf32(p + 4);
        if ((x != 0 && x != 1280) || (y != 0 && y != 720)) return false;
        corners |= 1u << ((x != 0) + 2 * (y != 0));
    }
    return corners == 15;
}

// The translucent sprite and solid quad pairs also draw world particles.
// Only the original 1280x720 and 640x512 orthographic canvases are UI.
bool Canvas(const uint8_t* matrix) {
    if (!matrix || ppc_ldf32(matrix + 60) != 1) return false;
    const float x = ppc_ldf32(matrix), y = ppc_ldf32(matrix + 20);
    return (x == 2.f / 1280 && y == -2.f / 720) || (x == 2.f / 640 && y == -2.f / 512);
}
}

void hellboy::UpdateView(uint32_t percent) {
    viewPercent.store(percent >= 75 && percent <= 125 && percent % 5 == 0 ? percent : 100,
                      std::memory_order_relaxed);
}

// The perspective path computes cot(vertical FOV / 2) in f13. Its next
// divide uses the local aspect in f12 for the horizontal coefficient. Change
// both before the stores so the guest also sees the new matrix for culling.
// Never edit the shared camera record, which the game saves and restores.
void HellboyProjection(PPCContext& ctx, uint8_t* base) {
    const auto camera = uint32_t(ctx.r[11]);
    const float aspect = app::PresentationAspect();
    const uint32_t percent = viewPercent.load(std::memory_order_relaxed);
    const float original = float(ctx.f[12]);
    const float nearZ = PPC_LDF32(camera + 8), farZ = PPC_LDF32(camera + 12);
    // 823B4AC4 and 823071F4 build the book and loading page at 60 degrees
    // with these fixed planes. Square shadow cameras have a separate aspect.
    const bool book = nearZ == 50 && farZ == 10000 && PPC_LDF32(camera + 4) == 1.04719758f;
    const bool world = !book && original == app::kOriginalAspect && nearZ > 0 && farZ > nearZ &&
                       ctx.f[13] > 0 && std::isfinite(ctx.f[13]);
    if (world) {
        if (aspect >= app::kOriginalAspect && aspect <= 32.f / 9) ctx.f[12] = aspect;
        if (percent != 100) ctx.f[13] = float(ctx.f[13] * 100 / percent);
    }
    static const bool trace = std::getenv("XEX_VIEW_TRACE") != nullptr;
    if (trace) {
        // B710 calls B4F0 in a 160-byte frame. B910 tail calls it directly.
        auto lr = PPC_LD32(ctx.r[1] + 168);
        if (lr == 0x8244B824) lr = PPC_LD32(ctx.r[1] + 328);
        static thread_local uint32_t counts[256]{};
        const auto n = ++counts[(lr >> 2) & 255];
        if (n <= 2 || n % 240 == 0)
            LOGR("view: caller=%08X world=%d near=%.4f far=%.4f aspect=%.6f->%.6f y=%.6f fov=%u",
                 lr, world, nearZ, farZ, original, ctx.f[12], ctx.f[13], percent);
    }
}

// Match original Xenos hashes on the untiled composition pass. A stretched
// post-process quad is intentional, since it contains the widened scene.
app::DrawPlacement hellboy::DrawPlacement(const gpu::State& s, const gpu::DrawArgs& draw,
                                          uint32_t width, uint32_t height) {
    using enum app::DrawPlacement;
    if (width != 1280 || height != 720 || s.tiled_height || s.tile_target || !s.vs || !s.ps ||
        s.Reg(gpu::kRbColorInfo) || (s.Reg(gpu::kRbSurfaceInfo) & 0x3fff) != 1280) return World;
    const uint64_t vs = s.vs->hash, ps = s.ps->hash;
    if (vs == 0xa42b9c6092f1f262 && ps == 0x6fb161cf0f5771a6)
        return Movie(draw) ? FullscreenVideo : Interface;
    if (vs == 0x5e626443e16f4006 && ps == 0x6b576ee69fdced40) return Interface;  // health dial
    if (vs == 0x2ca21517c2901dc5 && ps == 0x268655364ddf1f6b) {
        // The 3D book and text use the same guest program as alpha-tested sprites.
        const uint32_t color = s.Reg(gpu::kRbColorControl);
        const bool alphaTest = (color & 8) && (color & 7) != 7;
        return !alphaTest || Canvas(s.consts) ? Interface : World;
    }
    if (vs == 0x40cb1e2a0e5139f7 && (ps == 0x6572f941edb78911 || ps == 0x5098a351634841b5))
        return Canvas(s.consts) ? Interface : World;
    return World;
}
