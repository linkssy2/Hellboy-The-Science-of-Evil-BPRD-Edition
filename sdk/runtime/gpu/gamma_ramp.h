#pragma once
#include <array>
#include <cstdint>

namespace gpu {

// Three planar 256-entry channels, normalized to the full unsigned 16-bit range.
using GammaRamp = std::array<std::array<uint16_t, 256>, 3>;

inline GammaRamp ReadGammaRamp(const uint8_t* big_endian) {
    GammaRamp ramp{};
    for (auto& channel : ramp)
        for (auto& value : channel) {
            value = uint16_t(uint16_t(big_endian[0]) << 8 | big_endian[1]);
            big_endian += 2;
        }
    return ramp;
}

inline GammaRamp ReadDisplayGammaRamp(const uint8_t* big_endian) {
    auto ramp = ReadGammaRamp(big_endian);
    // Native display LUT words store ten significant bits in bits 6..15.
    for (auto& channel : ramp)
        for (auto& value : channel) value = uint16_t(((value >> 6) * 65535u + 511u) / 1023u);
    return ramp;
}

// Float4 packing matches a shader constant-buffer array. Alpha is not adjusted.
struct GammaConstants {
    std::array<std::array<float, 4>, 256> values{};
    GammaConstants() {
        for (uint32_t i = 0; i < 256; ++i)
            values[i] = {i / 255.0f, i / 255.0f, i / 255.0f, 0};
    }
    void Set(const GammaRamp& ramp) {
        for (uint32_t i = 0; i < 256; ++i)
            for (uint32_t c = 0; c < 3; ++c) values[i][c] = ramp[c][i] / 65535.0f;
    }
};

}  // namespace gpu
