// Headless Hellboy Guide fixture adapted from Crackdown/tools/test_guide_ui.cpp.
// No window, game, services or physical devices. Link to the release UI objects.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <unordered_set>

namespace {
int window_tag;
auto window = reinterpret_cast<HWND>(&window_tag);
bool focused = true;
// Supply only synthetic key/window state to the actual host adapter.
HWND Foreground() { return focused ? window : nullptr; }
}
#define GetForegroundWindow() Foreground()
#define GetAsyncKeyState(key) 0
#define IsIconic(handle) false
#include "../src/common/rexliveless.cpp"
#undef IsIconic
#undef GetAsyncKeyState
#undef GetForegroundWindow

// The HUD has a separate fixture with a mapped guest world.
void hellboy::fps::Present() {}
void hellboy::UpdateView(uint32_t) {}

#include "xam/xam.h"
#include "../third_party/rexliveless/src/audio.h"
#include "../third_party/rexliveless/src/file_picker.h"
#include "../third_party/rexliveless/src/live.h"
#include "../third_party/rexliveless/src/live_sessions.h"
#include "../third_party/rexliveless/src/live_stats.h"
#include "../third_party/rexliveless/src/ui.h"

namespace {
unsigned frames, installs, shutdowns, uploads, icon_draws;
unsigned ui_events, achievement_images;
uint64_t (*owner)();
input::Pad pads[app::kPorts];
std::unordered_set<uint64_t> textures;
rexglue_guide::Backend* users[rexglue_guide::live::kMaxUsers];
void Check(bool ok, const char* why) {
    if (!ok) { std::fprintf(stderr, "FAIL frame %u: %s\n", frames, why); std::exit(1); }
}
[[noreturn]] void Unexpected() { Check(false, "unexpected external or sign-in operation"); std::abort(); }
}

namespace app {
float PresentationAspect() { return kOriginalAspect; }
bool Save(std::string*, bool) { Unexpected(); }
Renderer DefaultRenderer() { return Renderer::D3D12; }
Settings& Get() {
    static Settings settings{.renderer = Renderer::D3D12};
    return settings;
}
void* Window() { return window; }
std::filesystem::path ExeDir() { Unexpected(); }
std::recursive_mutex& UiLock() { static std::recursive_mutex mutex; return mutex; }
}
namespace input {
Pad PollGuide(int port) { return pads[port]; }
bool Captured() { return hellboy::GuideOpen(); }
int KeyboardPort() { return 0; }
Pad Poll(int port, bool consume) {
    Pad pad = pads[port];
    if (Captured()) pad = {.connected = pad.connected};
    NotePhysicalPad(port, pad);
    if (!port) pad.connected = true;
    hellboy::Pad(port, pad, consume);
    return pad;
}
}
namespace gpu {
uint64_t CreateUiTexture(uint32_t width, uint32_t height, const uint8_t* pixels) {
    Check(width && height && pixels && width <= 4096 && height <= 4096, "valid icon pixels");
    const uint64_t id = 100 + ++uploads;
    textures.insert(id);
    return id;
}
void DestroyUiTexture(uint64_t id) { Check(textures.erase(id) == 1, "release icon exactly once"); }
}
namespace logx {
void Write(Level level, const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    std::vfprintf(stderr, fmt, args);
    va_end(args);
    Check(level != Level::Error, "Guide error");
}
}
namespace xam {
void SetAchievementOwner(uint64_t (*get)()) { owner = get; }
void ConfirmAchievements(uint64_t, const std::vector<uint32_t>&) { Unexpected(); }
std::vector<Achievement> Achievements() {
    return {{.id = 3, .gamerscore = 5, .image = 29, .name = "Local test", .description = "Synthetic"}};
}
std::vector<uint8_t> AchievementImage(uint32_t image) {
    Check(image == 29, "requested the local title's achievement icon");
    ++achievement_images;
    return {};
}
}
namespace rexglue_guide {
std::unique_ptr<Backend> CreateServerBackend(std::filesystem::path) { Unexpected(); }
namespace audio {
void Play(assets::Sound) {}
void SetEnabled(bool) {}
void Shutdown() {}
}
namespace guest {
void InstallExports() { ++installs; }
void Shutdown() { ++shutdowns; }
uint32_t RunningTitleId() { return 0x4B4E07D3; }
void Broadcast(uint32_t id, uint32_t data) {
    ::Check(id == xam::kNotifyUi && data == (ui_events % 2 == 0), "guest UI enter and leave");
    ++ui_events;
}
}
namespace file_picker {
void ChoosePicture(Done) { Unexpected(); }
}
namespace sessions {
void WithdrawHosted(const LiveSnapshot&) { if (users[0]) Unexpected(); }
void RefreshFriendSessions() { Unexpected(); }
std::string HostedSessionId() { Unexpected(); }
std::string HostGamertag(uint64_t) { Unexpected(); }
bool AcceptInvite(const std::string&, uint64_t, std::string*) { Unexpected(); }
}
namespace stats {
std::vector<Leaderboard> Leaderboards() { Unexpected(); }
Board TopRows(uint32_t) { Unexpected(); }
}
namespace live {
void Attach(int user, Backend* backend) { users[user] = backend; }
void Pump() {}
LiveSnapshot Snapshot(int user) { return users[user] ? users[user]->Snapshot() : LiveSnapshot{}; }
void NotifySigninChanged() { Unexpected(); }
void Connection::Update(const Backend* primary) { if (primary && primary->signed_in()) Unexpected(); }
void Post(std::function<void(Backend&)>) { Unexpected(); }
}
}

namespace {
void Tick(unsigned count, bool held) {
    for (unsigned i = 0; i < count; ++i) {
        ++frames;
        std::lock_guard lock(app::UiLock());
        ImGui::NewFrame();
        hellboy::DrawGuide(60);
        ImGui::Render();
        Check(hellboy::GuideOpen() == held && rexglue_guide::IsOpen() == held, "Guide input capture");
        for (int user = 0; user < app::kPorts; ++user)
            Check(!rexglue_guide::SignedIn(user), "no unrequested sign-in");
        auto* draws = ImGui::GetDrawData();
        for (const auto* list : draws->CmdLists) {
            for (const auto& cmd : list->CmdBuffer) {
                if (!cmd.ElemCount || cmd.TextureId == ImGui::GetIO().Fonts->TexID) continue;
                Check(textures.contains(uint64_t(cmd.TextureId)), "live icon in draw list");
                ++icon_draws;
            }
        }
    }
}
void F10(bool pressed, bool system = true) {
    ImGui::GetIO().AddKeyEvent(ImGuiKey_F10, pressed);
    intptr_t result = -1;
    const auto message = system ? (pressed ? WM_SYSKEYDOWN : WM_SYSKEYUP) : (pressed ? WM_KEYDOWN : WM_KEYUP);
    Check(hellboy::Message(window, message, VK_F10, 0, &result)
          && result == 0, "F10 consumed before Windows menu");
}
}

int main() {
    Check(_putenv_s("REXLIVELESS_MOCK", "1") == 0, "mock mode");
    // A brand new local test directory. No profile discovery or host account access.
    const auto dir = std::filesystem::current_path() /
        ("guide-fixture-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    Check(std::filesystem::create_directory(dir), "fresh test directory");
    Check(std::filesystem::create_directory(dir / "rexliveless"), "mock backend directory");
    std::ofstream(dir / "rexliveless/mock_account.txt") << "Fixture\n0\n0\n\n";
    ImGui::CreateContext();
    auto& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = {1920.f, 1080.f};
    io.DeltaTime = 1.f / 60.f;
    std::filesystem::path selected;
    std::string error;
    Check(hellboy::InitGuide(dir, selected, error) && selected == dir && error.empty(), "isolated Guide profile");
    Check(ImGui::GetIO().ConfigFlags & ImGuiConfigFlags_NoMouseCursorChange, "guest controls the client pointer");
    Check(installs == 1 && users[0] && users[0]->remembered_gamertag() == "Fixture", "one mock install");
    Check(owner && !owner(), "no online achievement owner while signed out");
    Check(io.Fonts->Fonts.Size == 7 && io.Fonts->Build(), "default font plus six Guide faces");
    io.Fonts->SetTexID(ImTextureID(uintptr_t(1)));
    Check(io.Fonts->Fonts.front()->FontSize == 13 && rexglue_guide::ui::Regular()->FindGlyphNoFallback(0x20ac),
          "original FPS font and Guide extended glyphs");
    Tick(150, false);
    // Mock mode always draws its warning, even with the dialog closed.
    const auto banner = ImGui::GetDrawData()->TotalVtxCount;
    Check(banner > 0 && users[0]->unofficial_server() == "mock server", "mock warning visible");
    hellboy::ReadMenuInput(hellboy::Mode::Menu, 1);
    hellboy::PressMenuButton(input::kX);
    hellboy::Message(window, WM_KEYDOWN, VK_RETURN, 0, nullptr);
    input::NoteKey(WM_KEYDOWN, VK_RETURN, 0);
    F10(true);
    Tick(30, true);
    Check(ImGui::GetDrawData()->TotalVtxCount > banner + 100, "visible Guide geometry");
    Check(input::Poll(0, true).connected && !input::Poll(0, true).buttons, "guest neutral while overlay is active");
    F10(false);
    Tick(2, true);
    F10(true);
    Tick(30, true);
    Check(ImGui::GetDrawData()->TotalVtxCount == banner, "closed UI still holds closing key");
    io.AddMouseButtonEvent(0, true);
    Tick(2, true);
    F10(false);
    Tick(2, true);
    io.AddMouseButtonEvent(0, false);
    Tick(5, false);
    input::Keystroke key;
    int port = 0;
    Check(!input::Poll(0, true).buttons && !input::TakeKeystroke(key) &&
          input::TakePadKeystroke(port, key) == input::KeyResult::Empty, "no queued presses after release");
    hellboy::Message(window, WM_KEYDOWN, VK_DOWN, 0, nullptr);
    Check(input::Poll(0, true).buttons == input::kDpadDown, "keyboard navigation resumes");
    hellboy::Message(window, WM_KEYUP, VK_DOWN, 0, nullptr);

    focused = false;
    pads[1].buttons = 0x0400;
    Tick(3, false);
    Check(hellboy::PcPrompts(), "background controller ignored");
    pads[1].buttons = 0;
    focused = true;
    Tick(2, false);
    pads[1].buttons = 0x0400;
    Tick(20, true);
    Check(users[1] && ImGui::GetDrawData()->TotalVtxCount > banner + 100, "second controller opened own Guide");
    Check(!hellboy::PcPrompts(), "Guide opening button selects controller");
    hellboy::Message(window, WM_KEYDOWN, 'W', 0, nullptr);
    hellboy::Message(window, WM_KEYUP, 'W', 0, nullptr);
    Tick(1, true);
    Check(hellboy::PcPrompts(), "held Guide button does not reclaim keyboard input");
    pads[1].buttons = 0;
    pads[1].lx = 600;
    Tick(1, true);
    Check(hellboy::PcPrompts(), "Guide ignores stick drift");
    pads[1].lx = 24000;
    Tick(1, true);
    Check(!hellboy::PcPrompts(), "Guide sees controller navigation while guest is neutral");
    pads[1].lx = 0;
    Tick(3, true);
    // Simulate a lost Windows Alt release. The fake hardware has both keys up.
    focused = false;
    io.AddKeyEvent(ImGuiMod_Alt, true);
    io.AddKeyEvent(ImGuiKey_LeftAlt, true);
    Tick(3, true);
    Check(!io.KeyAlt && !ImGui::IsKeyDown(ImGuiKey_LeftAlt), "stale Alt recovered");
    focused = true;
    pads[1].buttons = 0x0400;
    Tick(20, true);
    Check(ImGui::GetDrawData()->TotalVtxCount == banner, "closed UI still holds closing button");
    pads[1].buttons = 0;
    Tick(65, false);
    Check(!achievement_images && !ui_events, "Guide only until the title requests a page");
    using rexglue_guide::live::TitlePage;
    for (auto page : {TitlePage::Achievements, TitlePage::Friends, TitlePage::Messages}) {
        const auto previous = ui_events;
        rexglue_guide::live::RequestPage(page);
        Tick(30, true);
        Check(ui_events == previous + 1 && ImGui::GetDrawData()->TotalVtxCount > banner + 100, "title page opens");
        if (page == TitlePage::Achievements)
            Check(achievement_images, "signed-out achievement page reads local title records");
        io.AddKeyEvent(ImGuiKey_Escape, true);
        Tick(30, true);
        Check(ui_events == previous + 2 && ImGui::GetDrawData()->TotalVtxCount == banner,
              "Back closes the title UI and holds the key until release");
        io.AddKeyEvent(ImGuiKey_Escape, false);
        Tick(5, false);
    }
    F10(true, false);
    Tick(15, true);
    Check(hellboy::PcPrompts(), "F10 selects keyboard");
    Check(uploads && icon_draws, "Guide uploaded and drew icons");
    hellboy::ShutdownGuide();
    hellboy::ShutdownGuide();
    Check(shutdowns == 1 && !users[0] && !users[1] && textures.empty() && !hellboy::GuideOpen() &&
          !rexglue_guide::IsOpen(), "one shutdown while open, all resources released");
    F10(false, false);
    Tick(1, false);
    Check(!ImGui::GetDrawData()->TotalVtxCount, "no draw after shutdown");
    ImGui::DestroyContext();
    std::printf("PASS: %u frames, %u textures, %u image draws, F10, controller, mouse, Alt, "
                "signed-out achievements, Friends and Messages prompts, UI notifications, shutdown, mock offline\n",
                frames, uploads, icon_draws);
}
