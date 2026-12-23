#pragma once

#include <array>
#include <cstdint>
#include <string_view>
#include <vector>

namespace hellboy::warmup {

// MKVideo compiles its shaders from HLSL in the XEX on the first movie.
// Reproduce that specific color conversion using the registers declared by
// the verified source. Check both the source and the emitted program before
// passing it to the same translator as an in-game draw.
inline std::vector<uint32_t> MoviePixel(std::string_view source) {
    std::array<uint32_t, 3> sampler{};
    std::array<uint32_t, 4> constant{};
    auto slots = [&](std::string_view prefix, auto& registers) {
        auto text = source;
        for (auto& reg : registers) {
            auto pos = text.find(prefix);
            if (pos == text.npos) return false;
            text.remove_prefix(pos + prefix.size());
            if (text.empty() || text.front() < '0' || text.front() > '9') return false;
            reg = text.front() - '0';
        }
        return true;
    };
    if (!slots("register( s", sampler) || !slots("register( c", constant)) return {};
    const auto [red, green, blue, scale] = constant;

    // Two Xenos control-flow pairs. Fetch the three planes, allocate color
    // output, then execute six ALU instructions and finish.
    constexpr uint32_t exec = 1 << 12, end = 2 << 12, absolute = 1 << 9, alloc = 12u << 28;
    std::vector<uint32_t> code{
        2 | (3 << 12) | (0b010101 << 16), exec | absolute, alloc | (2 << 25),
        5 | (6 << 12), end | absolute, 0,
    };
    uint32_t component = 0;
    for (auto plane : {sampler[0], sampler[2], sampler[1]}) {
        constexpr uint32_t fetch = 1, r1 = 1 << 12, valid = 1 << 19, xy = 1 << 28;
        constexpr uint32_t from_sampler = (31 << 24) | (0x1ff << 12), keep = 0xfff;
        const uint32_t mask = keep & ~(7u << (3 * component++));
        code.insert(code.end(), {fetch | r1 | valid | (plane << 20) | xy, from_sampler | mask, 1 << 14});
    }
    // Swizzles are relative to the destination channel in Xenos ALU words.
    struct Input { uint32_t reg; std::string_view swizzle; bool temp = false; };
    auto alu = [&](uint32_t vector, uint32_t scalar, uint32_t dest, uint32_t vm, uint32_t sm,
                   Input a, Input b, Input c = {0, "xyzw"}) {
        uint32_t swizzles = 0, args = vector << 24, n = 0;
        for (const auto& src : {a, b, c}) {
            const auto shift = 16 - 8 * n;
            for (unsigned lane = 0; lane < 4; ++lane) {
                auto source_lane = std::string_view("xyzw").find(src.swizzle[lane]);
                swizzles |= uint32_t((source_lane - lane) & 3) << (shift + 2 * lane);
            }
            args |= src.reg << shift;
            if (src.temp) args |= 1u << (31 - n);
            ++n;
        }
        code.insert(code.end(), {dest | (vm << 16) | (sm << 20) | (scalar << 26), swizzles, args});
    };
    constexpr uint32_t add = 0, mul = 1, select = 12, dot4 = 15, dot3 = 16;
    constexpr uint32_t mul_prev = 3, max_s = 5, retain = 50, output = 1 << 15;
    const Input planes{1, "yxzz", true};
    alu(mul, retain, 0, 1, 0, {blue, "wwww"}, {scale, "xxxx"});
    alu(dot3, max_s, 0, 4, 0, planes, {blue, "zxyy"}, {red, "wwww"});
    alu(dot3, mul_prev, 0, 8, 2, planes, {red, "zxyy"}, {scale, "xxxx"});
    alu(select, retain, 1, 15, 0, {255, "xxxy"}, planes, {scale, "xxxx"});
    alu(dot4, retain, output, 2, 0, {1, "xyzw", true}, {green, "zxyw"});
    alu(add, max_s, output, 5, 8, {0, "wzzz", true}, {0, "yxxx", true}, {scale, "wwww"});
    code.resize(code.size() + 3);
    return code;
}
}  // namespace hellboy::warmup
