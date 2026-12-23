#pragma once
#include <string>

namespace gpu {
// A shader may be used with several vertex declarations. Test the complete
// conversion and swizzle at draw-uniform frequency, retaining the generic path.
inline bool SpecializePackedFetch(std::string& source) {
    constexpr char anchor[] = "    uint fmt = d.z & 63;";
    const size_t at = source.find(anchor);
    if (at == std::string::npos || source.find(anchor, at + 1) != std::string::npos) return false;
    source.insert(at, R"(    [branch] if (d.y == 28 && d.w == 0xA88 && d.z == 0x2F9) {
        uint3 xyz = g_vertices.Load3(at);
        return float4(asfloat(Swap(xyz.x, 2)), asfloat(Swap(xyz.y, 2)), asfloat(Swap(xyz.z, 2)), 1);
    }
    [branch] if (d.y == 28 && d.w == 0xA88 && d.z == 0x247) {
        uint word = Swap(g_vertices.Load(at), 2);
        return float4(Comp(word, 0, 10, 1), Comp(word, 10, 10, 1), Comp(word, 20, 10, 1), 1);
    }
)");
    return true;
}
} // namespace gpu
