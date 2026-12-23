#pragma once
#include <atomic>
#include <cstdint>

namespace gpu {

// The title producer records these counters and switches the trial after Present.
// Mode bits select wide span comparisons (1) and tighter mesh bounds (2).
struct GeometryTrialState {
    std::atomic<int> mode{-1};
    std::atomic<uint64_t> eligible_draws{}, eligible_bytes{};
};
inline GeometryTrialState geometry_trial;

inline bool GeometryTrialActive() noexcept {
    return geometry_trial.mode.load(std::memory_order_relaxed) >= 0;
}
inline bool GeometryTrialTightMesh(bool fallback, uint32_t saved_bytes) noexcept {
    const int mode = geometry_trial.mode.load(std::memory_order_relaxed);
    if (mode < 0) return fallback;
    geometry_trial.eligible_draws.fetch_add(1, std::memory_order_relaxed);
    geometry_trial.eligible_bytes.fetch_add(saved_bytes, std::memory_order_relaxed);
    return (mode & 2) != 0;
}

}  // namespace gpu
