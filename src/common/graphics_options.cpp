#include "graphics_options.h"
#include "fps.h"
#include "shadow_resolution.h"
#include "app/app.h"
#include "gpu/backend.h"
#include <toml++/toml.hpp>

#include <array>
#include <set>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifdef _WIN32
#include <windows.h>
#else
#include "app/host_window.h"
#endif

namespace hellboy::graphics {
namespace {
using app::AspectRatio;
using app::DisplayMode;
using app::Renderer;
using Size = std::pair<uint32_t, uint32_t>;

// Only the menu's fields participate in preview and rollback. Input, audio and
// other settings may have changed independently while the page was open.
struct Options {
    Renderer renderer;
    DisplayMode mode;
    Size size;
    bool vsync;
    uint32_t scale, cap, aniso;
    bool showFps;
    AspectRatio aspect;
    uint32_t fov, msaa;
    bool asyncShaders, texturePacks;
    uint32_t shadow;
    bool operator==(const Options&) const = default;
};

Options Read(const app::Settings& s, bool showFps = fps::enabled, uint32_t shadow = ShadowResolution()) {
    return {s.renderer, s.display_mode, {s.width, s.height}, s.vsync, s.render_percent, s.fps_cap, s.aniso,
            showFps, s.aspect_ratio, s.fov_percent, s.msaa, s.async_shaders, s.custom_textures, shadow};
}

void Write(const Options& value) {
    auto& s = app::Get();
    bool display = s.display_mode != value.mode || s.width != value.size.first || s.height != value.size.second;
    s.renderer = value.renderer;
    s.display_mode = value.mode;
    s.width = value.size.first;
    s.height = value.size.second;
    s.vsync = value.vsync;
    s.render_percent = value.scale;
    s.fps_cap = value.cap;
    s.aniso = value.aniso;
    s.aspect_ratio = value.aspect;
    s.fov_percent = value.fov;
    s.msaa = value.msaa;
    s.async_shaders = value.asyncShaders;
    s.custom_textures = value.texturePacks;
    shadow_resolution.store(value.shadow, std::memory_order_relaxed);
    fps::enabled = value.showFps;
    if (display) app::ApplyDisplay();
}

// Shared by the guest menu and the recovery timer under app::UiLock().
Options previous{}, draft{};
bool opened = false;
std::set<Size> fullscreen, sizes;
std::string status;
#ifdef _WIN32
HANDLE timer = nullptr;
uint64_t HostTicks() { return GetTickCount64(); }
#else
SDL_TimerID timer = 0;
using app::HostTicks;
#endif
uint64_t deadline = 0;

void ReadModes() {
    fullscreen = {{0, 0}};
#ifdef _WIN32
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    auto window = static_cast<HWND>(app::Window());
    if (window && GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTOPRIMARY), &info)) {
        DEVMODEW mode{};
        mode.dmSize = sizeof(mode);
        for (DWORD i = 0; EnumDisplaySettingsW(info.szDevice, i, &mode); ++i) {
            if (mode.dmPelsWidth >= 640 && mode.dmPelsHeight >= 480)
                fullscreen.emplace(mode.dmPelsWidth, mode.dmPelsHeight);
        }
    }
#else
    for (auto mode : app::HostDisplayModes()) fullscreen.emplace(mode.width, mode.height);
#endif
    sizes = {{0, 0}, {1280, 720}, {1600, 900}, {1920, 1080}, {2560, 1080}, {2560, 1440},
             {3440, 1440}, {3840, 1080}, {3840, 1600}, {3840, 2160}, {5120, 1440}};
    if (previous.size.first && previous.size.second) sizes.insert(previous.size);
    sizes.insert(fullscreen.begin(), fullscreen.end());
}

template<class T, class Range>
void Step(T& value, const Range& choices, int direction) {
    auto first = std::begin(choices), end = std::end(choices);
    auto it = std::find(first, end, value);
    if (direction > 0) {
        if (it == end || ++it == end) it = first;
    } else {
        if (it == first) it = end;
        --it;
    }
    value = *it;
}

bool Supported(Renderer renderer) {
    return gpu::Renderer(renderer) == renderer && gpu::Supported(renderer);
}

bool NeedsResolution() {
    return draft.mode == DisplayMode::Fullscreen &&
           (draft.mode != previous.mode || draft.size != previous.size) && !fullscreen.contains(draft.size);
}

bool EndPreview() {
    if (!timer) return false;
    // Do not wait for a callback that may itself be waiting for UiLock.
#ifdef _WIN32
    DeleteTimerQueueTimer(nullptr, std::exchange(timer, nullptr), nullptr);
#else
    SDL_RemoveTimer(std::exchange(timer, 0));
#endif
    return app::SetSaveDeferred(false);
}

void Restore(bool pending) {
    // The SDK can fall back to a working renderer during a failed switch.
    if (app::Get().renderer != draft.renderer) previous.renderer = app::Get().renderer;
    Write(previous);
    if (pending && !app::Save()) status = "Could not save settings.";
}

void Cancel(const char* message) {
    status = message;
    if (timer) Restore(EndPreview());
    previous = draft = Read(app::Get());
}

void Check() {
    const auto renderer = app::Get().renderer;
    if (timer) {
        if (renderer != draft.renderer) Cancel("Renderer unavailable. Reverted.");
        else if (HostTicks() >= deadline) Cancel("Changes reverted.");
    } else if (previous.renderer != renderer) {
        if (draft.renderer == previous.renderer) draft.renderer = renderer;
        previous.renderer = renderer;
    }
}

bool Ready() {
    return opened && draft != previous && !NeedsResolution() && (!timer || gpu::ActiveRenderer() == draft.renderer);
}

// Recovery must also run with the game paused or the display blank.
#ifdef _WIN32
void CALLBACK Recover(void*, BOOLEAN) {
    std::lock_guard lock(app::UiLock());
    if (timer) Check();
}
#else
uint32_t Recover(void*, SDL_TimerID id, uint32_t interval) {
    std::lock_guard lock(app::UiLock());
    if (timer == id) Check();
    return timer == id ? interval : 0;
}
#endif
}  // namespace

void Load(const void* table) {
    const auto side = (*static_cast<const toml::table*>(table))["shadow_resolution"].value_exact<int64_t>().value_or(0);
    shadow_resolution = std::find(shadow_sizes.begin(), shadow_sizes.end(), side) != shadow_sizes.end() ? uint32_t(side) : 0;
}

void Save(void* table) {
    static_cast<toml::table*>(table)->insert_or_assign("shadow_resolution", int64_t(ShadowResolution()));
}

void Open() {
    std::lock_guard lock(app::UiLock());
    Cancel("");
    ReadModes();
    opened = true;
}

void Close() {
    std::lock_guard lock(app::UiLock());
    if (opened) Cancel("");
    opened = false;
}

void Update() {
    std::lock_guard lock(app::UiLock());
    if (opened) Check();
}

const char* Label(int row) {
    static constexpr const char* labels[] = {
        "Renderer", "Window Mode", "Resolution", "VSync", "Render Scale", "Frame Limit", "Filtering", "FPS Graph",
        "Aspect Ratio", "Field of View", "MSAA", "Shaders", "Texture Packs", "Shadow Map"
    };
    static_assert(std::size(labels) == kRows);
    return row >= 0 && row < kRows ? labels[row] : "";
}

std::string Value(int row) {
    std::lock_guard lock(app::UiLock());
    switch (row) {
    case 0: return app::RendererName(draft.renderer);
    case 1: return draft.mode == DisplayMode::Fullscreen ? "Fullscreen" :
                   draft.mode == DisplayMode::Windowed ? "Windowed" : "Borderless";
    case 2: return draft.size.first && draft.size.second
                 ? std::to_string(draft.size.first) + "x" + std::to_string(draft.size.second) : "Desktop";
    case 3: return draft.vsync ? "On" : "Off";
    case 4: return std::to_string(draft.scale) + "%";
    case 5: return draft.cap == app::kFpsCapRefresh ? "Refresh Rate" :
                   draft.cap ? std::to_string(draft.cap) + " FPS" : "Unlimited";
    case 6: return draft.aniso ? std::to_string(draft.aniso) + "x" : "Game Default";
    case 7: return draft.showFps ? "On" : "Off";
    case 8: return draft.aspect == AspectRatio::Display ? "Display" :
                   draft.aspect == AspectRatio::Ratio21x9 ? "21:9" :
                   draft.aspect == AspectRatio::Ratio32x9 ? "32:9" : "16:9";
    case 9: return std::to_string(draft.fov) + "%";
    case 10: return draft.msaa > 1 ? std::to_string(draft.msaa) + "x" : "Off";
    case 11: return draft.asyncShaders ? "Async" : "Sync";
    case 12: return draft.texturePacks ? "On" : "Off";
    case 13: return draft.shadow ? std::to_string(draft.shadow) : "Auto";
    default: return {};
    }
}

const char* Hint(int row) {
    switch (row) {
    case 8: return "Display fits wide screens";
    case 9: return "100% is the original view";
    case 10: return "Smooths geometry edges";
    case 11: return "Async may skip new effects";
    case 12: return "Load custom textures";
    case 13: return "Auto follows render scale";
    default: return "Left / Right to change";
    }
}

void Cycle(int row, int direction) {
    std::lock_guard lock(app::UiLock());
    if (!opened || timer || !direction || row < 0 || row >= kRows) return;
    Check();
    status.clear();
    switch (row) {
    case 0: {
        constexpr Renderer choices[] = {Renderer::D3D12, Renderer::D3D11, Renderer::Vulkan};
        auto old = draft.renderer;
        do { Step(draft.renderer, choices, direction); }
        while (draft.renderer != old && !Supported(draft.renderer));
        if (old == draft.renderer) status = "No other renderer available.";
        break;
    }
    case 1: {
        constexpr DisplayMode modes[] = {DisplayMode::Fullscreen, DisplayMode::Borderless, DisplayMode::Windowed};
        Step(draft.mode, modes, direction);
        break;
    }
    case 2: Step(draft.size, draft.mode == DisplayMode::Fullscreen ? fullscreen : sizes, direction); break;
    case 3: draft.vsync = !draft.vsync; break;
    case 4: Step(draft.scale, std::array{50u, 75u, 100u, 125u, 150u, 175u, 200u}, direction); break;
    case 5: Step(draft.cap, std::array{app::kFpsCapRefresh, 30u, 60u, 90u, 120u, 144u, 165u, 240u, 0u}, direction); break;
    case 6: Step(draft.aniso, std::array{0u, 2u, 4u, 8u, 16u}, direction); break;
    case 7: draft.showFps = !draft.showFps; break;
    case 8: Step(draft.aspect, std::array{AspectRatio::Original, AspectRatio::Display,
                                         AspectRatio::Ratio21x9, AspectRatio::Ratio32x9}, direction); break;
    case 9: Step(draft.fov, std::array{75u, 80u, 85u, 90u, 95u, 100u, 105u, 110u, 115u, 120u, 125u}, direction); break;
    case 10: Step(draft.msaa, std::array{0u, 2u, 4u, 8u}, direction); break;
    case 11: draft.asyncShaders = !draft.asyncShaders; break;
    case 12: draft.texturePacks = !draft.texturePacks; break;
    case 13: Step(draft.shadow, shadow_sizes, direction); break;
    }
}

void Defaults() {
    std::lock_guard lock(app::UiLock());
    if (!opened || timer) return;
    app::Settings defaults;
    defaults.async_shaders = false;  // Match the port's first-run shader policy.
    draft = Read(defaults, false, 0);
    if (!Supported(draft.renderer)) draft.renderer = app::Get().renderer;
    status.clear();
}

void Apply() {
    std::lock_guard lock(app::UiLock());
    if (!opened) return;
    Check();
    // The player may have moved the window to a different monitor.
    if (!timer && draft.mode == DisplayMode::Fullscreen) ReadModes();
    if (!Ready()) return;
    bool renderer = draft.renderer != previous.renderer;
    if (!timer) {
        if (renderer && !Supported(draft.renderer)) {
            status = "Renderer unavailable.";
            return;
        }
        if (draft.mode != previous.mode || draft.size != previous.size || renderer || draft.scale != previous.scale ||
            draft.aspect != previous.aspect || draft.fov != previous.fov || draft.msaa != previous.msaa ||
            draft.shadow != previous.shadow) {
#ifdef _WIN32
            HANDLE recovery = nullptr;
            if (!CreateTimerQueueTimer(&recovery, nullptr, Recover, nullptr, 250, 250, WT_EXECUTEDEFAULT)) {
#else
            auto recovery = SDL_AddTimer(250, Recover, nullptr);
            if (!recovery) {
#endif
                status = "Could not start preview.";
                return;
            }
            timer = recovery;
            deadline = HostTicks() + 15000;
            app::SetSaveDeferred(true);
        }
        Write(draft);
        if (timer) return;
    }
    bool pending = EndPreview();
    if (app::Save(nullptr, renderer)) {
        previous = draft;
        status = "Settings saved.";
    } else {
        status = "Save failed. Retry Apply.";
        Restore(pending);
    }
}

void Revert() {
    std::lock_guard lock(app::UiLock());
    if (opened) Cancel("Changes reverted.");
}

bool Previewing() {
    std::lock_guard lock(app::UiLock());
    return timer != 0;
}

bool CanApply() {
    std::lock_guard lock(app::UiLock());
    if (opened) Check();
    return Ready();
}

bool Dirty() {
    std::lock_guard lock(app::UiLock());
    return opened && draft != previous;
}

std::string Status() {
    std::lock_guard lock(app::UiLock());
    if (timer) {
        auto now = HostTicks();
        auto seconds = deadline > now ? (deadline - now + 999) / 1000 : 0;
        return (Ready() ? "Keep changes? " : "Switching... ") + std::to_string(seconds) + "s";
    }
    if (NeedsResolution()) return "Choose a fullscreen size.";
    return status;
}
}  // namespace hellboy::graphics
