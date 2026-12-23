#pragma once
#include <cstdint>
#include <vector>

namespace xaudio {

struct MapEntry {
    uint8_t in;
    uint8_t out;
    float volume;
    float current = volume;
};

// XDK 4802's automatic matrix for an omitted map. An explicit empty map stays empty.
inline std::vector<MapEntry> DefaultChannelMap(uint32_t in, uint32_t out) {
    std::vector<MapEntry> map;
    if (!in || !out) return map;
    if (in <= 6 && (in == out || out == 1)) {
        for (uint32_t c = 0; c < in; ++c)
            map.push_back({uint8_t(c), uint8_t(out == 1 ? 0 : c), 1.0f});
    } else if ((in == 1 || in == 2) && (out == 2 || out == 4 || out == 6)) {
        map = {{0, 0, 1.0f}, {uint8_t(in == 1 ? 0 : 1), 1, 1.0f}};
    } else if (in == 4 && out == 6) {
        map = {{0, 0, 1.0f}, {1, 1, 1.0f}, {2, 4, 1.0f}, {3, 5, 1.0f}};
    }
    return map;
}

}  // namespace xaudio
