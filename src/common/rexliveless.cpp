#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#ifdef _WIN32
#include <windows.h>
#else
#include "app/host_window.h"
#endif
#include "rexliveless.h"
#include "aspect.h"
#include "app/app.h"
#include "core/input.h"
#include "gpu/backend.h"
#include "input.h"
#include "fps.h"
#include "xam/xam.h"
#include <rex/ui/ui_system.h>
#include <rexglue_guide/guide.h>
#include "../../third_party/rexliveless/src/guest.h"
#include "../../third_party/rexliveless/src/input.h"
#include "../../third_party/rexliveless/src/live.h"
#include "../../third_party/rexliveless/src/live_sessions.h"

namespace hellboy {
namespace {
rex::ui::IUISystem ui;
bool installed = false;  // guarded by app::UiLock
}

// ImGui is ready here, and the guest import table hasn't been bound yet.
bool InitGuide(const std::filesystem::path& portable, std::filesystem::path& selected, std::string&) {
    std::lock_guard lock(app::UiLock());
    selected = portable;
    ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
    auto* atlas = ImGui::GetIO().Fonts;
    if (atlas->Fonts.empty()) atlas->AddFontDefault();
    rexglue_guide::ConfigureFonts(atlas);
    rexglue_guide::Config config;
    config.title_name = "Hellboy: The Science of Evil";
    config.data_dir = selected / "rexliveless";
    config.sign_in_at_startup = [] { return false; };
    config.create_texture = [](uint32_t width, uint32_t height, const uint8_t* rgba) {
        return ImTextureID(gpu::CreateUiTexture(width, height, rgba));
    };
    config.destroy_texture = [](ImTextureID texture) { gpu::DestroyUiTexture(uint64_t(texture)); };
    rexglue_guide::Install(ui, std::move(config));
    rexglue_guide::guest::InstallExports();
    xam::SetAchievementOwner([]() -> uint64_t {
        const auto player = rexglue_guide::live::Snapshot();
        return player.signed_in ? player.me.xuid : 0;
    });
    installed = true;
    return true;
}

void DrawGuide(double) {
    UpdateView(app::Get().fov_percent);
    if (!installed) return;
#ifdef _WIN32
    auto window = static_cast<HWND>(app::Window());
    const bool focused = window && window == GetForegroundWindow() && !IsIconic(window);
    // A missed Alt release on focus loss would stall the Guide's release gate.
    auto& io = ImGui::GetIO();
    const bool left = GetAsyncKeyState(VK_LMENU) & 0x8000, right = GetAsyncKeyState(VK_RMENU) & 0x8000;
    if (!left && ImGui::IsKeyDown(ImGuiKey_LeftAlt)) io.AddKeyEvent(ImGuiKey_LeftAlt, false);
    if (!right && ImGui::IsKeyDown(ImGuiKey_RightAlt)) io.AddKeyEvent(ImGuiKey_RightAlt, false);
    if (!left && !right && io.KeyAlt) io.AddKeyEvent(ImGuiMod_Alt, false);
#else
    auto window = static_cast<app::HostWindow>(app::Window());
    const bool focused = window && window == app::FocusedWindow() && !app::Minimized(window);
#endif
    for (int port = 0; port < app::kPorts; ++port) {
        const auto pad = focused ? input::PollGuide(port) : input::Pad{};
        ObserveGuidePad(port, pad);
        rexglue_guide::ObservePad(port, pad.buttons, pad.left_trigger, pad.right_trigger, pad.lx, pad.ly, 0);
    }
    fps::Present();
    ui.Draw();
    SetGuideOpen(rexglue_guide::IsOpen());
}

void ShutdownGuide() {
    rexglue_guide::LiveSnapshot primary;
    {
        std::lock_guard lock(app::UiLock());
        if (!installed) return;
        installed = false;
        primary = rexglue_guide::live::Snapshot();
        rexglue_guide::Shutdown();
        SetGuideOpen(false);
    }
    // Session withdrawal can wait on the service. Keep it outside the UI lock.
    rexglue_guide::sessions::WithdrawHosted(primary);
    rexglue_guide::guest::Shutdown();
}
}
