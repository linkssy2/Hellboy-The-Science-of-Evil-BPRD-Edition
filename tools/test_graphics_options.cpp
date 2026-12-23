// Built by tools/test_runtime.cmd with the release toml++ headers.
#undef NDEBUG
#include <cassert>
#include "../src/common/graphics_options.cpp"

namespace {
bool deferred, queued, fail, kept;
int saves, displays;
app::Renderer active = app::Renderer::D3D12;
}

namespace app {
Settings& Get() { static Settings s; return s; }
Renderer DefaultRenderer() { return Renderer::D3D12; }
void* Window() { return nullptr; }
std::recursive_mutex& UiLock() { static std::recursive_mutex m; return m; }
void ApplyDisplay() { ++displays; }
bool SetSaveDeferred(bool value) {
    deferred = value;
    return !value && std::exchange(queued, false);
}
bool Save(std::string*, bool keep) {
    if (deferred) return queued = true;
    kept = keep;
    ++saves;
    return !fail;
}
}
namespace gpu {
app::Renderer Renderer(app::Renderer r) { return r; }
app::Renderer ActiveRenderer() { return active; }
bool Supported(app::Renderer r) { return r != app::Renderer::D3D11; }
}

int main() {
    using namespace hellboy::graphics;
    auto& s = app::Get();
    s.width = 1350;
    s.height = 760;
    s.display_mode = app::DisplayMode::Windowed;
    Open();
    assert(!Dirty() && !CanApply() && Value(2) == "1350x760");
    for (int i = 0; i < kRows; ++i) {
        auto before = Value(i);
        Cycle(i, 1);
        assert(*Label(i) && Dirty());
        Cycle(i, -1);
        assert(!Dirty() && Value(i) == before);
    }
    Cycle(1, 1);
    assert(!CanApply() && !Status().empty());  // Custom window size is not a monitor mode.
    Cycle(2, 1);
    assert(CanApply() && Value(2) == "Desktop");
    Revert();
    Cycle(3, 1);
    Cycle(5, -1);
    Cycle(6, -1);
    Cycle(7, 1);
    assert(!hellboy::fps::enabled && Value(7) == "On");
    assert(s.vsync && s.aniso == 0 && s.fps_cap == app::kFpsCapRefresh);
    Apply();
    assert(!s.vsync && s.aniso == 16 && s.fps_cap == 0 && !Previewing());
    assert(hellboy::fps::enabled);
    assert(saves == 1 && !kept && !Dirty());

    Cycle(0, 1);
    assert(Value(0) == "Vulkan");
    Cycle(2, 1);
    Apply();
    assert(Previewing() && deferred && !CanApply() && displays == 1);
    Apply();  // Renderer still starting.
    assert(saves == 1);
    s.audio_output = 2;
    app::Save();
    s.renderer = active;  // Failed renderer switch.
    Update();
    assert(!Previewing() && !deferred && !Dirty() && displays == 2);
    assert(s.width == 1350 && s.height == 760 && s.audio_output == 2 && saves == 2 && !kept);
    Cycle(0, -1);
    Apply();
    active = s.renderer;
    assert(CanApply());
    Apply();
    assert(!Dirty() && !deferred && kept && saves == 3 && active == app::Renderer::Vulkan);

    Cycle(4, 1);
    Cycle(7, -1);
    Apply();
    assert(Previewing() && s.render_percent == 125 && !hellboy::fps::enabled);
    {
        std::lock_guard lock(app::UiLock());
        deadline = 0;  // Force the real timer's next tick, without a guest frame.
    }
    for (int i = 0; i < 40 && Previewing(); ++i) Sleep(50);
    assert(!Previewing() && !deferred && !Dirty() && s.render_percent == 100 && saves == 3);
    assert(hellboy::fps::enabled && Value(7) == "On");

    Cycle(2, -1);
    Apply();
    fail = true;
    Apply();
    assert(s.width == 1350 && CanApply() && !Previewing() && !deferred);
    fail = false;
    Apply();
    Apply();
    assert(s.width == 1280 && !Dirty());
    Cycle(7, 1);
    fail = true;
    Apply();
    assert(hellboy::fps::enabled && CanApply() && !Previewing());
    fail = false;
    Apply();
    assert(!hellboy::fps::enabled && !Dirty());
    Cycle(7, -1);
    Apply();
    Defaults();
    assert(Value(7) == "Off" && hellboy::fps::enabled);
    Apply();
    assert(!hellboy::fps::enabled);
    Close();
    assert(!Dirty() && !Previewing() && !deferred && s.renderer == active && s.width == 1280 && hellboy::fps::enabled);

    // Both pages edit one transaction. Timed previews roll back everything,
    // including a mixed change to the basic page and an advanced setting.
    Open();
    const auto original = Read(s);
    Cycle(8, -1);
    Cycle(9, 1);
    Cycle(10, 1);
    Cycle(11, -1);
    Cycle(12, 1);
    Cycle(13, -1);
    Cycle(7, 1);
    assert(Value(8) == "32:9" && Value(9) == "105%" && Value(10) == "2x");
    assert(Value(11) == "Sync" && Value(12) == "Off" && Read(s) == original);
    Apply();
    assert(Previewing() && deferred && s.aspect_ratio == app::AspectRatio::Ratio32x9 && s.fov_percent == 105);
    assert(s.msaa == 2 && !s.async_shaders && !s.custom_textures && !hellboy::fps::enabled);
    assert(hellboy::ShadowResolution() == 2688);
    Revert();
    assert(!Previewing() && Read(s) == original && !Dirty());

    Cycle(8, 1);
    Cycle(9, -1);
    Cycle(10, -1);
    assert(Value(8) == "Display" && Value(9) == "95%" && Value(10) == "8x");
    Apply();
    fail = true;
    Apply();
    assert(!Previewing() && !deferred && Read(s) == original && CanApply());
    fail = false;
    Apply();
    Apply();
    assert(s.msaa == 8 && s.fov_percent == 95 && s.aspect_ratio == app::AspectRatio::Display);
    for (int i = 0; i < 6; ++i) Cycle(9, -1);
    assert(Value(9) == "120%");
    Cycle(8, 1);
    assert(Value(8) == "21:9");
    Defaults();
    assert(Value(8) == "16:9" && Value(9) == "100%" && Value(10) == "Off" &&
           Value(11) == "Sync" && Value(12) == "On");
    Close();
    assert(s.msaa == 8 && s.fov_percent == 95);
    toml::table settings;
    for (auto side : hellboy::shadow_sizes) {
        settings.insert_or_assign("shadow_resolution", int64_t(side));
        Load(&settings);
        assert(hellboy::ShadowResolution() == side);
        settings.clear();
        Save(&settings);
        assert(settings["shadow_resolution"].value_exact<int64_t>() == side);
    }
    settings.insert_or_assign("shadow_resolution", 0x100000540LL);
    Load(&settings);
    assert(!hellboy::ShadowResolution());
    std::puts("PASS basic and advanced graphics, preview, recovery, persistence and rollback");
}
