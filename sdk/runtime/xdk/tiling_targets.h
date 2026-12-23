#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

#include "gpu/state.h"

namespace xdk {

// The XDK uses the tiled extent only while every bound target matches BeginTiling's targets.
inline bool MatchesTilingTargets(const std::array<uint32_t, 5>& current, const std::array<uint32_t, 5>& saved) {
    for (size_t i = 0; i < current.size(); ++i)
        if (current[i] && current[i] != saved[i]) return false;
    return true;
}

// Overlapping tile guard bands must survive until the later tile copies them from the merged host target.
inline std::vector<gpu::Rect> TilingClearRects(gpu::Rect copy, gpu::Rect selectedBounds,
                                             std::span<const gpu::Rect> tiles, uint32_t select) {
    auto valid = [](const gpu::Rect& r) { return r.x1 < r.x2 && r.y1 < r.y2; };
    auto intersect = [](const gpu::Rect& a, const gpu::Rect& b) {
        return gpu::Rect{std::max(a.x1, b.x1), std::max(a.y1, b.y1),
                         std::min(a.x2, b.x2), std::min(a.y2, b.y2)};
    };
    if (select && valid(selectedBounds)) copy = intersect(copy, selectedBounds);
    if (!valid(copy)) return {};
    std::vector<gpu::Rect> result{copy};
    if (!select) return result;
    const size_t count = std::min<size_t>(tiles.size(), 16);
    size_t first = 0;
    while (first < count && !(select >> (2 * first) & 3)) ++first;
    for (size_t i = first + 1; i < count; ++i) {
        if (select >> (2 * i) & 3) continue;
        std::vector<gpu::Rect> next;
        auto append = [&](gpu::Rect r) { if (valid(r)) next.push_back(r); };
        for (const gpu::Rect& r : result) {
            const gpu::Rect cut = intersect(r, tiles[i]);
            if (!valid(cut)) {
                next.push_back(r);
                continue;
            }
            append({r.x1, r.y1, r.x2, cut.y1});
            append({r.x1, cut.y2, r.x2, r.y2});
            append({r.x1, cut.y1, cut.x1, cut.y2});
            append({cut.x2, cut.y1, r.x2, cut.y2});
        }
        result = std::move(next);
    }
    return result;
}

}  // namespace xdk
