#undef NDEBUG
#include <cassert>
#include <cstdio>
#include "../src/common/shadow_resolution.h"

int main() {
    using namespace gpu;
    using hellboy::ShadowMapSide;
    State s{};
    auto reg = [&](uint32_t r) -> uint32_t& { return s.regs[r - kRegFirst]; };
    reg(kRbSurfaceInfo) = 0x15000550;
    reg(kPaScWindowScissorBr) = 0x05400540;
    for (auto depth : {0x00700736u, 0x00700772u}) {
        reg(kRbDepthControl) = depth;
        assert(ShadowMapSide(s) == 1344);
    }
    reg(kPaScWindowScissorBr) |= 0x80008000;
    reg(kPaScWindowScissorTl) = 0x80000000;
    assert(ShadowMapSide(s) == 1344);
    for (auto r : {kRbSurfaceInfo, kRbDepthInfo, kRbColorMask, kRbDepthControl,
                   kPaScWindowScissorTl, kPaScWindowScissorBr}) {
        reg(r) ^= 1;
        assert(ShadowMapSide(s) == 0);
        reg(r) ^= 1;
    }
    s.tiled_width = 1280;
    assert(ShadowMapSide(s) == 0);
    s.tiled_width = 0;
    s.tiled_height = 720;
    assert(ShadowMapSide(s) == 0);
    s.tiled_height = 0;
    reg(kPaScWindowScissorBr) = (720u << 16) | 1280u;
    assert(ShadowMapSide(s) == 0);
    assert(hellboy::ShadowResolution() == 0);
    for (auto side : hellboy::shadow_sizes) {
        hellboy::shadow_resolution = side;
        assert(hellboy::ShadowResolution() == side);
    }
    std::puts("PASS 1344 shadow depth draws and clears, scissor flags, other targets, tiling and choices");
}
