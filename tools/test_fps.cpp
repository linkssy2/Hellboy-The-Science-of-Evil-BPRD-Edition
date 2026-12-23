// See tools/test_runtime.cmd for the same ImGui and toml++ paths as the game.
#undef NDEBUG
#include <cassert>
#include <sstream>
#include "../src/common/fps.cpp"
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace kernel { uint8_t* g_base; }
namespace mem { bool IsCommitted(uint32_t p) { return p / kPage == 0x82D98; } }
namespace app { float PresentationAspect() { return kOriginalAspect; } }
namespace hellboy {
bool guide;
bool GuideOpen() { return guide; }
}
namespace rexglue_guide::ui { ImFont* Semibold() { return ImGui::GetFont(); } }

int main() {
    using namespace hellboy::fps;
    for (float cap : {30.f, 60.f, 90.f, 120.f, 144.f, 240.f}) {
        History history;
        history.Add(120);
        assert(!history.count);
        for (int i = 0; i < 480; ++i) history.Add(1000 / cap);
        assert(history.count == history.samples.size());
        assert(std::abs(1000 / history.mean - cap) < .001);
        assert(std::abs(history.mean - 1000 / cap) < .001);
        history.Add(900);
        assert(history.mean == 0 && !history.count);
        history.Add(11);
        assert(history.count == 1 && history.samples[0] == 11);
    }

    toml::table table;
    Load(&table);
    assert(!enabled);
    table.insert("show_fps", "true");
    Load(&table);
    assert(!enabled);
    enabled = true;
    Save(&table);
    std::ostringstream settings;
    settings << table;
    enabled = false;
    auto saved = toml::parse(settings.str());
    Load(&saved);
    assert(enabled);

    // Only the page containing the title's guest globals is backed.
    kernel::g_base = static_cast<uint8_t*>(VirtualAlloc(nullptr, 1ull << 32, MEM_RESERVE, PAGE_NOACCESS));
    assert(kernel::g_base && VirtualAlloc(kernel::g_base + 0x82D98000, mem::kPage, MEM_COMMIT, PAGE_READWRITE));
    kernel::W32(0x82D98188, 0x82D98500);
    kernel::W32(0x82D98404, 0x82D98600);
    kernel::W32(0x82D98600 + 48, 0x82D98700);
    kernel::W32(0x82D98700 + 12, 0x82D98420);
    Observe(true);
    assert(position == Position::Hidden);
    kernel::W32(0x82D98700 + 12, 0xAAE8E8A0);
    Observe(true);
    assert(position == Position::Right);

    ImGui::CreateContext();
    auto& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.Fonts->Build();
    auto render = [](bool visible) {
        ImGui::NewFrame();
        Present();
        const auto& vertices = ImGui::GetBackgroundDrawList()->VtxBuffer;
        assert(!vertices.empty() == visible);
        const auto size = ImGui::GetIO().DisplaySize;
        for (auto& v : vertices) {
            assert(v.pos.x > 0 && v.pos.x < size.x);
            assert(v.pos.y > 0 && v.pos.y < size.y * .3f);
        }
        ImGui::Render();
    };
    for (ImVec2 size : {ImVec2(640,480), ImVec2(1280,720), ImVec2(3440,1440), ImVec2(3840,2160)}) {
        io.DisplaySize = size;
        for (int i = 0; i < 200; ++i) render(true);
    }
    kernel::W32(0x82D98408, 0x82D98600);
    Observe(true);
    assert(position == Position::Center);
    render(true);
    hellboy::guide = true;
    render(false);
    hellboy::guide = false;
    Observe(false);
    render(false);
    Observe(true);
    enabled = false;
    render(false);
    ImGui::DestroyContext();
    VirtualFree(kernel::g_base, 0, MEM_RELEASE);
}
