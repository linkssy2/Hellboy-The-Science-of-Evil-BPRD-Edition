#pragma once
#include <algorithm>
#include <atomic>
#include <cstdint>
#include "gpu/xenos_format.h"

namespace gpu {
// The menu publishes in half-mip steps. Renderers latch the requested value before recording work.
inline std::atomic<int> g_texture_sharpness{0};
inline void SetTextureSharpness(int steps) {
    g_texture_sharpness.store(std::clamp(steps, -1, 1), std::memory_order_relaxed);
}
inline int TextureSharpness() { return g_texture_sharpness.load(std::memory_order_relaxed); }
struct State;
using MaterialTextureSlots = uint32_t (*)(const State&);
inline std::atomic<MaterialTextureSlots> g_material_texture_slots{nullptr};

struct MaterialSampling {
    uint32_t slots = 0;
    int steps = 0;
    bool operator==(const MaterialSampling&) const = default;
    int For(uint32_t slot) const { return slot < 32 && ((slots >> slot) & 1u) ? steps : 0; }
};
inline MaterialSampling MaterialTextures(const State& draw, bool pixel, int steps) {
    if (!pixel || !steps) return {};
    auto select = g_material_texture_slots.load(std::memory_order_acquire);
    const uint32_t slots = select ? select(draw) : 0;
    return slots ? MaterialSampling{slots, steps} : MaterialSampling{};
}
inline float MaterialLodBias(const xenos::TextureFetch& t, uint32_t mip_filter, int steps) {
    const float authored = t.lod_bias / 32.0f;
    if (!steps || t.dimension != xenos::Dimension::D2 || t.stacked_layers != 1 || !t.mip_base ||
        t.mip_max <= t.mip_min || mip_filter == 2) return authored;
    return authored - 0.5f * steps;
}
}  // namespace gpu
