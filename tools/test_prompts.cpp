// Standalone test: compile with src/common/prompts.cpp, /Isrc /Isdk/runtime.
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <cstring>
#include <fstream>
#include "common/bindings.h"
#include "common/prompts.h"
#include "gpu/texturedumper.h"

using namespace gpu::texturedumper;
namespace {
RuntimePack pack{};
std::array<int, hellboy::bindings::kRows> active{
    'W','S','A','D','I','K','J','L','Q','F',32,4,16,'E','R','G','Z','C',38,40,37,39,13,'T',1,0,17,2};

bool Same(const Level& a, const Level& b, unsigned x, unsigned y, unsigned w = 79, unsigned h = 80) {
    for (unsigned i = y; i < y + h; ++i)
        if (std::memcmp(&a.px[i * a.pitch + x * 4], &b.px[i * b.pitch + x * 4], w * 4)) return false;
    return true;
}
}
void gpu::texturedumper::SetRuntimePack(RuntimePack p) { pack = p; }
std::array<int, hellboy::bindings::kRows> hellboy::bindings::Snapshot() { return active; }

int main(int argc, char** argv) {
    using namespace hellboy::prompts;
    constexpr uint64_t atlas = 0x14A84962623C8B4Bull;
    Install();
    assert(!pack.variant());
    xenos::TextureFetch t{};
    t.width = 1024;
    t.height = 512;
    assert(pack.covers(t, DXGI_FORMAT_BC3_UNORM));
    assert(!pack.covers(t, DXGI_FORMAT_BC1_UNORM));
    assert(pack.matches(atlas) && !pack.matches(atlas ^ 1));
    Level source{std::vector<uint8_t>(4096 * 128), 4096};
    // Optionally exercise an extracted, untiled font and emit raw RGBA for review.
    if (argc == 3) {
        std::ifstream dds(argv[1], std::ios::binary);
        assert(dds.seekg(128).read(reinterpret_cast<char*>(source.px.data()), source.px.size()));
    }
    Image playing, edited;
    Update(true, true);
    auto first = pack.variant();
    assert(first && first == pack.variant());
    assert(!pack.generate(first, atlas ^ 1, source, playing));
    assert(!pack.generate(first, atlas, {}, playing));
    assert(pack.generate(first, atlas, source, playing));
    auto& base = playing.levels.front();
    assert(playing.width == 1024 && playing.height == 512 && base.pitch == 4096);
    assert(base.px.size() == base.pitch * playing.height);
    if (argc == 3) {
        std::ofstream raw(argv[2], std::ios::binary);
        assert(raw.write(reinterpret_cast<const char*>(base.px.data()), base.px.size()));
    } else {
        for (unsigned i = 174 * base.pitch; i < base.px.size(); ++i) assert(!base.px[i]);
    }
    active[8] = 0;      // X becomes mouse-only
    active[9] = 'P';    // Y has two glyphs
    active[0] = 'U';    // left stick
    Update(true, true);
    auto next = pack.variant();
    assert(next && next != first);
    assert(!pack.generate(first, atlas, source, edited));
    assert(pack.generate(next, atlas, source, edited));
    auto& after = edited.levels.front();
    assert(!Same(base, after, 577, 0) && !Same(base, after, 415, 0));
    assert(!Same(base, after, 0, 0, 89, 90) && !Same(base, after, 243, 82));
    assert(Same(base, after, 820, 0) && Same(base, after, 0, 174, 1024, 338));
    Update(true, false);
    auto menu = pack.variant();
    assert(menu && menu != next);
    assert(pack.generate(menu, atlas, source, edited));
    assert(!Same(base, edited.levels.front(), 162, 82)); // Action -> Enter
    assert(!Same(base, edited.levels.front(), 81, 92));  // Finisher -> Esc
    assert(!Same(base, edited.levels.front(), 334, 0));  // Grab -> Ctrl
    Update(false, true);
    assert(!pack.variant());
    Update(true, true);
    assert(pack.variant() == next);
    Update(true, false);
    assert(pack.variant() == menu);
    std::puts("Prompt atlas, bindings, navigation, and controller fallback passed");
}
