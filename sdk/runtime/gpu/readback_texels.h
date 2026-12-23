#pragma once
#include "gpu/xenos_format.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <vector>

namespace gpu {
struct ReadbackFootprint {
    uint32_t width = 0, height = 0, row_pitch = 0;
    uint64_t offset = 0, bytes = 0;  // copied footprint, not grow-only buffer capacity
};

struct ReadbackCopy {
    xenos::TextureFetch texture;
    xenos::Level level{};
    uint32_t row_pitch = 0;
    float scale = 0;
    uint64_t offset = 0;
};

// A queued copy owns its destination descriptor; a later lock may reuse the address.
inline bool PrepareReadbackCopy(const xenos::TextureFetch& t, float scale, const ReadbackFootprint& fp,
                                ReadbackCopy& copy) {
    if (!std::isfinite(scale) || scale <= 0 || !fp.width || !fp.height || fp.offset > fp.bytes) return false;
    const auto& format = xenos::Info(t.format);
    if (!t.base || t.mip_min || t.dimension != xenos::Dimension::D2 ||
        format.block != 1 || format.convert != xenos::Convert::None || format.host_bytes != format.bytes) return false;
    const auto levels = xenos::Levels(t);
    if (levels.empty()) return false;
    const auto& level = levels[0];
    const uint32_t w = std::min(t.width, level.pitch_blocks), h = std::min(t.height, level.rows_blocks);
    if (!w || !h || uint64_t(fp.width) * format.bytes > fp.row_pitch) return false;
    // Match the writer's float arithmetic before converting a source coordinate to an integer.
    const float last_x = (float(w - 1) + 0.5f) * scale;
    const float last_y = (float(h - 1) + 0.5f) * scale;
    if (!std::isfinite(last_x) || !std::isfinite(last_y) ||
        double(last_x) >= double(fp.width) || double(last_y) >= double(fp.height)) return false;
    const uint64_t end = uint64_t(last_y) * fp.row_pitch + (uint64_t(last_x) + 1) * format.bytes;
    if (end > fp.bytes - fp.offset) return false;
    copy = {t, level, fp.row_pitch, scale, fp.offset};
    return true;
}

// Sample unchanged texel centers, then swap and tile whole contiguous runs.
inline void WriteReadbackTexels(uint8_t* memory, const uint8_t* p, uint32_t row_pitch, float scale,
                                const xenos::TextureFetch& t, const xenos::Level& l) {
    const uint32_t bytes = xenos::Info(t.format).bytes;
    const uint32_t log2 = uint32_t(std::countr_zero(bytes));
    const uint32_t w = std::min(t.width, l.pitch_blocks), h = std::min(t.height, l.rows_blocks);
    if (!w || !h) return;
    // Preserve the original stride and write order for non-power-of-two formats.
    if (!std::has_single_bit(bytes)) {
        for (uint32_t y = 0; y < h; ++y) {
            const uint8_t* row = p + size_t((y + .5f) * scale) * row_pitch;
            for (uint32_t x = 0; x < w; ++x) {
                uint8_t texel[16];
                std::memcpy(texel, row + size_t((x + .5f) * scale) * bytes, bytes);
                xenos::SwapEndian(texel, bytes, t.endian);
                const uint32_t index = t.tiled ? xenos::TiledOffset2D(x, y, l.pitch_blocks, log2)
                                               : y * l.pitch_blocks + x;
                std::memcpy(memory + (size_t(index) << log2), texel, bytes);
            }
        }
        return;
    }
    // Same contiguous micro-tile runs as xenos::CopyLevel, starting at x = 0.
    const uint32_t run = t.tiled ? std::min(8u, 16u >> log2) : w;
    const uint32_t unit = t.endian == xenos::Endian::Swap8In16 ? 2 : 4;
    const bool span = t.endian == xenos::Endian::None || bytes % unit == 0;
    std::vector<uint8_t> sampled(size_t(w) * bytes);
    std::vector<size_t> source_x;
    if (scale != 1.0f) {
        source_x.resize(w);
        for (uint32_t x = 0; x < w; ++x) source_x[x] = size_t((x + 0.5f) * scale) * bytes;
    }
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t* row = p + size_t((y + 0.5f) * scale) * row_pitch;
        if (scale == 1.0f) std::memcpy(sampled.data(), row, size_t(w) * bytes);
        else if (bytes == 4) for (uint32_t x = 0; x < w; ++x)
            std::memcpy(sampled.data() + size_t(x) * 4, row + source_x[x], 4);
        else for (uint32_t x = 0; x < w; ++x)
            std::memcpy(sampled.data() + size_t(x) * bytes, row + source_x[x], bytes);
        if (span) xenos::SwapEndian(sampled.data(), sampled.size(), t.endian);
        else for (uint32_t x = 0; x < w; ++x)
            xenos::SwapEndian(sampled.data() + size_t(x) * bytes, bytes, t.endian);
        for (uint32_t x = 0; x < w; x += run) {
            const uint32_t index = t.tiled ? xenos::TiledOffset2D(x, y, l.pitch_blocks, log2)
                                           : y * l.pitch_blocks + x;
            std::memcpy(memory + size_t(index) * bytes, sampled.data() + size_t(x) * bytes,
                        size_t(std::min(run, w - x)) * bytes);
        }
    }
}
}
