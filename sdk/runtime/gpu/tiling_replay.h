#pragma once
#include <algorithm>
#include <cstddef>
#include <span>

#include "gpu/resolve_geometry.h"

namespace gpu {

struct ReplayTile {
    Rect rect;
    int32_t x, y;  // the XDK aligns the physical tile origin down to 32 pixels
};

inline ReplayTile MakeReplayTile(Rect r) { return {r, r.x1 & ~31, r.y1 & ~31}; }

inline bool ValidReplayTiles(std::span<const Rect> tiles) {
    if (tiles.empty() || tiles.size() > 16) return false;
    for (const Rect& r : tiles)
        if (r.x1 < 0 || r.y1 < 0 || r.x2 <= r.x1 || r.y2 <= r.y1 || r.x2 > 16384 || r.y2 > 16384)
            return false;
    return true;
}

inline bool TileSelected(uint32_t select, size_t tile) {
    return !select || (tile < 16 && (select >> (tile * 2) & 3));
}

// Visit every command, including skipped commands whose register-bank deltas still change later commands.
template <class Select, class Begin, class Visit>
void VisitTiledCommands(std::span<const Rect> tiles, size_t commands, Select select, Begin begin, Visit visit) {
    for (size_t i = 0; i < tiles.size(); ++i) {
        const ReplayTile tile = MakeReplayTile(tiles[i]);
        begin(tile);
        for (size_t c = 0; c < commands; ++c) visit(c, tile, TileSelected(select(c), i));
    }
}

inline int32_t TileSigned15(uint32_t n) { return int32_t((n & 0x7FFF) ^ 0x4000) - 0x4000; }

// Geometry is translated by the window offset. Scissor coordinates are made explicitly local once.
// A freshly copied worker state can read its four inputs from the original register bank.
inline bool LocalizeTiledState(State& s, const State& source, const ReplayTile& tile) {
    s.predicated = {};
    s.tiled_width = s.tiled_height = 0;
    if (!source.tile_target) return true;
    const uint32_t offset = source.Reg(kPaScWindowOffset);
    const int32_t old_x = TileSigned15(offset), old_y = TileSigned15(offset >> 16);
    const uint32_t tl = source.Reg(kPaScWindowScissorTl), br = source.Reg(kPaScWindowScissorBr);
    const int32_t sx = tl >> 31 ? 0 : old_x, sy = tl >> 31 ? 0 : old_y;
    Rect sc{int32_t(tl & 0x7FFF) + sx, int32_t(tl >> 16 & 0x7FFF) + sy,
            int32_t(br & 0x7FFF) + sx, int32_t(br >> 16 & 0x7FFF) + sy};
    sc.x1 = std::clamp(sc.x1, tile.rect.x1, tile.rect.x2);
    sc.y1 = std::clamp(sc.y1, tile.rect.y1, tile.rect.y2);
    sc.x2 = std::clamp(sc.x2, sc.x1, tile.rect.x2);
    sc.y2 = std::clamp(sc.y2, sc.y1, tile.rect.y2);
    sc = {sc.x1 - tile.x, sc.y1 - tile.y, sc.x2 - tile.x, sc.y2 - tile.y};
    const uint32_t mode = source.Reg(kPaSuScModeCntl);
    const int32_t x = ((mode & (1u << 16)) ? old_x : 0) - tile.x;
    const int32_t y = ((mode & (1u << 16)) ? old_y : 0) - tile.y;
    if (x < -16384 || x > 16383 || y < -16384 || y > 16383) return false;
    s.regs[kPaScWindowOffset - kRegFirst] = (uint32_t(x) & 0x7FFF) | (uint32_t(y) & 0x7FFF) << 16;
    s.regs[kPaSuScModeCntl - kRegFirst] = mode | (1u << 16);
    s.regs[kPaScWindowScissorTl - kRegFirst] = 0x80000000u | uint32_t(sc.x1) | uint32_t(sc.y1) << 16;
    s.regs[kPaScWindowScissorBr - kRegFirst] = uint32_t(sc.x2) | uint32_t(sc.y2) << 16;
    s.tiled_width = uint32_t(tile.rect.x2 - tile.x);
    s.tiled_height = uint32_t(tile.rect.y2 - tile.y);
    s.changed_regs[0] = s.changed_regs[1] = ~0ull;
    return true;
}

inline bool LocalizeTiledState(State& s, const ReplayTile& tile) {
    return LocalizeTiledState(s, s, tile);
}

inline Rect LocalizeTileRect(Rect r, const ReplayTile& tile) {
    return {r.x1 - tile.x, r.y1 - tile.y, r.x2 - tile.x, r.y2 - tile.y};
}

// A shared prefix can only start from independently cleared complete slices. A target with a larger surface
// pitch also has pixels outside the recorded clear. The backend separately checks the actual resources and format.
inline bool WholeSharedTileClear(const State& s, uint32_t flags, const Rect* rect, std::span<const Rect> tiles) {
    if (tiles.size() != 2 || !s.tile_target || flags != (1u | kClearZ | kClearStencil) ||
        !TileSelected(s.tile_select, 0) || !TileSelected(s.tile_select, 1)) return false;
    const Rect& upper = tiles[0];
    const Rect& lower = tiles[1];
    if (upper.x1 || upper.y1 || lower.x1 || lower.y1 <= 0 || (lower.y1 & 31) ||
        upper.x2 != lower.x2 || lower.y1 > upper.y2 || upper.y2 >= lower.y2 ||
        s.tiled_width != uint32_t(upper.x2) || s.tiled_height != uint32_t(lower.y2) ||
        (s.Reg(kRbSurfaceInfo) & 0x3FFFu) > s.tiled_width) return false;
    if (rect && (rect->x1 > 0 || rect->y1 > 0 || rect->x2 < upper.x2 || rect->y2 < lower.y2)) return false;
    for (const Rect& r : tiles) {
        State local = s;
        if (!LocalizeTiledState(local, MakeReplayTile(r)) || local.Reg(kPaScWindowScissorTl) != 0x80000000u ||
            local.Reg(kPaScWindowScissorBr) != (local.tiled_width | local.tiled_height << 16)) return false;
    }
    return true;
}

inline bool LocalizeTiledResolve(ResolveArgs& r, bool tile_target, const ReplayTile& tile) {
    if (!tile_target) return r.rect.x1 < r.rect.x2 && r.rect.y1 < r.rect.y2;
    if (!ClipResolveToTiles(r, tile.rect)) return false;
    r.rect = LocalizeTileRect(r.rect, tile);
    return true;
}

}  // namespace gpu
