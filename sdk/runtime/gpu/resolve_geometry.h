#pragma once
#include <algorithm>
#include <cmath>

#include "gpu/state.h"

namespace gpu {

inline Rect HostPixelRect(const Rect& r, float scale) {
    auto edge = [scale](int32_t v) { return int32_t(std::ceil(v * scale - 0.5f)); };
    return {edge(r.x1), edge(r.y1), edge(r.x2), edge(r.y2)};
}

struct ResolveBlit { Rect destination; float source_x, source_y, source_width, source_height; };

inline ResolveBlit ScaleResolveBlit(const ResolveArgs& r, float src, float dst) {
    const Rect to = HostPixelRect({r.dst_x, r.dst_y, r.dst_x + r.rect.x2 - r.rect.x1,
                                   r.dst_y + r.rect.y2 - r.rect.y1}, dst);
    const float ratio = src / dst;
    return {to, r.rect.x1 * src + (to.x1 - r.dst_x * dst) * ratio,
                r.rect.y1 * src + (to.y1 - r.dst_y * dst) * ratio,
                (to.x2 - to.x1) * ratio, (to.y2 - to.y1) * ratio};
}

// One viewport and one sample position must describe both destination attachments.
inline bool CanPairWorldResolves(const ResolveArgs& z, const ResolveArgs& c, const Rect& predicate) {
    auto whole = [](const ResolveArgs& r) {
        return r.dst_base && r.dst_faces == 1 && !r.dst_face && !r.clear && !r.dst_x && !r.dst_y &&
               !r.rect.x1 && !r.rect.y1 && r.rect.x2 > 0 && r.rect.y2 > 0 &&
               uint32_t(r.rect.x2) == r.dst_pitch && uint32_t(r.rect.y2) == r.dst_height;
    };
    return z.source == 4 && c.source == 0 && z.dst_base != c.dst_base && whole(z) && whole(c) &&
           z.dst_pitch == c.dst_pitch && z.dst_height == c.dst_height &&
           (predicate.x2 <= predicate.x1 || predicate.y2 <= predicate.y1 ||
            (predicate.x1 <= 0 && predicate.y1 <= 0 && predicate.x2 >= z.rect.x2 && predicate.y2 >= z.rect.y2));
}

// A tile predicate limits both the copy and its following clear on a merged host target.
inline bool ClipResolveToTiles(ResolveArgs& r, const Rect& tiles) {
    if (tiles.x2 > tiles.x1 && tiles.y2 > tiles.y1) {
        const Rect clipped{std::max(r.rect.x1, tiles.x1), std::max(r.rect.y1, tiles.y1),
                           std::min(r.rect.x2, tiles.x2), std::min(r.rect.y2, tiles.y2)};
        if (clipped.x2 <= clipped.x1 || clipped.y2 <= clipped.y1) return false;
        r.dst_x += clipped.x1 - r.rect.x1;
        r.dst_y += clipped.y1 - r.rect.y1;
        r.rect = clipped;
    }
    return r.rect.x2 > r.rect.x1 && r.rect.y2 > r.rect.y1;
}

}  // namespace gpu
