#pragma once

#include "gpu/state.h"

#include <array>
#include <atomic>

namespace hellboy {

inline constexpr std::array<uint32_t, 5> shadow_sizes{0, 672, 1344, 2016, 2688};
inline std::atomic<uint32_t> shadow_resolution{0};

inline uint32_t ShadowResolution() {
    return shadow_resolution.load(std::memory_order_relaxed);
}

// The 1344-square depth pass has a 1360-pixel pitch. Its resolve feeds
// texture slot 3. The clear can retain the preceding draw's depth control.
inline uint32_t ShadowMapSide(const gpu::State& s) {
    const auto depth = s.Reg(gpu::kRbDepthControl);
    if (s.Reg(gpu::kRbSurfaceInfo) != 0x15000550 || s.Reg(gpu::kRbDepthInfo) != 0 ||
        s.Reg(gpu::kRbColorMask) != 0 || (depth != 0x00700736 && depth != 0x00700772) ||
        (s.Reg(gpu::kPaScWindowScissorTl) & 0x7FFF7FFFu) ||
        (s.Reg(gpu::kPaScWindowScissorBr) & 0x7FFF7FFFu) != 0x05400540 ||
        s.tiled_width || s.tiled_height) return 0;
    return 1344;
}

}  // namespace hellboy
