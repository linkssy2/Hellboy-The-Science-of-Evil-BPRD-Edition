#pragma once

namespace gpu {

inline constexpr char kResolveHlsl[] = R"(
cbuffer R : register(b0) {
    float4 src_rect; float4 opts;
#if DISPLAY_GAMMA
    float4 gamma_ramp[256];
#endif
};
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    float2 t = float2(id & 1, id >> 1);
    o.p = float4(t.x * 2 - 1, 1 - t.y * 2, 0, 1);
    o.uv = src_rect.xy + t * src_rect.zw;
    return o;
}
#if MS
Texture2DMS<float4> img : register(t0);
#else
Texture2D<float4> img : register(t0);
SamplerState ls : register(s0);
#endif
#if DUAL_RESOLVE
#if MS
Texture2DMS<float> zimg : register(t1);
#else
Texture2D<float> zimg : register(t1);
#endif
float4 ps(O i, out float depth : SV_Target1) : SV_Target0 {
#else
float4 ps(O i) : SV_Target {
#endif
    int2 at = int2(i.uv);
#if MS
    float4 c = 0;
#if DUAL_RESOLVE
    float z = 0;
#endif
    for (uint s = 0; s < uint(opts.x); s++) {
        c += img.Load(at, s);
#if DUAL_RESOLVE
        z += zimg.Load(at, s);
#endif
    }
    c /= opts.x;
#if DUAL_RESOLVE
    depth = 1 - z / opts.x;
#endif
#elif FILTER
    float2 size;
    img.GetDimensions(size.x, size.y);
    float4 c = img.SampleLevel(ls, i.uv / size, 0);
#else
    float4 c = img.Load(int3(at, 0));
#if DUAL_RESOLVE
    depth = 1 - zimg.Load(int3(at, 0));
#endif
#endif
    // depth is held reversed
    c = opts.y != 0 ? 1 - c.xxxx : c;
    c.rgb *= opts.z != 0 ? opts.z : 1;
    c *= opts.w != 0 ? opts.w : 1;
#if DISPLAY_GAMMA
    float3 p = saturate(c.rgb) * 255;
    uint3 lo = uint3(p), hi = min(lo + 1, 255);
    float3 t = p - lo;
    c.r = lerp(gamma_ramp[lo.r].r, gamma_ramp[hi.r].r, t.r);
    c.g = lerp(gamma_ramp[lo.g].g, gamma_ramp[hi.g].g, t.g);
    c.b = lerp(gamma_ramp[lo.b].b, gamma_ramp[hi.b].b, t.b);
#endif
    return c;
}
)";

}  // namespace gpu
