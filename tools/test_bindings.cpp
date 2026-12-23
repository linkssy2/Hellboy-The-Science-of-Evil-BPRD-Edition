#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <imgui.h>
#include "../src/common/bindings.h"
#include "../src/common/input.h"
#include "../src/common/aim.cpp"
#include "app/app.h"
#include "core/input.h"
#include <toml++/toml.hpp>
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include "core/keystrokes.cpp"
#include "core/pad_keystrokes.cpp"

namespace {
toml::table saved;
bool fail;
input::Pad Press(std::initializer_list<int> pressed, input::Pad pad = {}) {
    std::array<bool, 256> keys{};
    for (int key : pressed) keys[key] = true;
    hellboy::bindings::Merge(pad, keys);
    return pad;
}
}

namespace app {
void* Window() { return nullptr; }
float PresentationAspect() { return kOriginalAspect; }
std::recursive_mutex& UiLock() { static std::recursive_mutex m; return m; }
bool Save(std::string*, bool) {
    if (fail) return false;
    hellboy::bindings::Save(&saved);
    return true;
}
}

namespace ImGui {
ImGuiContext* GetCurrentContext() { return nullptr; }
ImGuiIO& GetIO() { std::abort(); }
}
namespace input {
int KeyboardPort() { return 0; }
bool Captured() { return hellboy::GuideOpen(); }
Pad Poll(int port, bool consume) {
    Pad pad{.connected = port == 0};
    hellboy::Pad(port, pad, consume);
    return pad;
}
}

static uint16_t NextPadPress() {
    int port = 0;
    input::Keystroke stroke;
    while (input::TakePadKeystroke(port, stroke) == input::KeyResult::Success)
        if (stroke.flags & input::kKeyDown) return stroke.vk;
    return 0;
}

static void TestMenuInput() {
    using namespace input;
    using hellboy::Mode;
    using hellboy::ReadMenuInput;
    auto key = [](int vk, bool down) { hellboy::Message(nullptr, down ? WM_KEYDOWN : WM_KEYUP, vk, 0, nullptr); };
    auto poll = [](bool consume = true, Pad pad = {}) {
        hellboy::Pad(0, pad, consume);
        return pad;
    };
    key(VK_RETURN, true);
    key(VK_RETURN, false);
    key('W', true);
    assert(poll(false).buttons == kStart);
    auto mixed = poll(true, {.buttons = kX, .lx = 512});
    assert(mixed.buttons == (kStart | kX) && mixed.lx == 512 && mixed.ly == 32767);
    assert(!poll().buttons && poll().ly == 32767);
    hellboy::Message(nullptr, WM_KILLFOCUS, 0, 0, nullptr);
    assert(!poll().ly && !NextPadPress());

    ReadMenuInput(Mode::Menu, 1);
    key('W', true);
    assert(NextPadPress() == 0x5810 && poll().buttons == kDpadUp && !poll().ly);
    ReadMenuInput(Mode::Menu, 2);
    assert(!poll().buttons && !NextPadPress());
    hellboy::PressMenuButton(kA);
    assert(poll(false).buttons == kA && poll().buttons == kA && !poll().buttons);
    ReadMenuInput(Mode::Edit, 2);
    key(VK_DOWN, true);
    assert(ReadMenuInput(Mode::Edit, 2).buttons == kDpadDown);
    key(VK_RETURN, true);  // Keep Down held while confirming the selected row.
    assert(ReadMenuInput(Mode::Edit, 2).buttons == kA);
    hellboy::Message(nullptr, WM_KEYDOWN, VK_RETURN, 1L << 30, nullptr);
    assert(!ReadMenuInput(Mode::Edit, 2).buttons);
    key(VK_DOWN, false);
    key(VK_RETURN, false);
    key(VK_UP, true);
    key(VK_RIGHT, true);
    assert(ReadMenuInput(Mode::Edit, 2).buttons == (kDpadUp | kDpadRight));
    ReadMenuInput(Mode::Capture, 2);
    key('E', true);
    assert(ReadMenuInput(Mode::Capture, 2).key == 'E' && !poll().buttons);
    ReadMenuInput(Mode::Pause, 3);
    key(VK_ESCAPE, true);
    assert(poll().buttons == kStart);
    ReadMenuInput(Mode::Play, 0);
    key(VK_ESCAPE, true);
    assert(poll().buttons == kStart);
}

static void TestGuideInput() {
    using namespace hellboy;
    auto send = [](UINT msg, WPARAM key) {
        intptr_t result = -1;
        if (Message(nullptr, msg, key, 0, &result)) return result == 0;
        input::NoteKey(msg, key, 0);
        return false;
    };
    ReadMenuInput(Mode::Capture, 1);
    for (UINT msg : {WM_KEYDOWN, WM_KEYUP, WM_SYSKEYDOWN, WM_SYSKEYUP}) assert(send(msg, VK_F10));
    input::Keystroke stroke;
    assert(!ReadMenuInput(Mode::Capture, 1).key && !input::TakeKeystroke(stroke));

    // A key, controller and mouse press are waiting when the Guide takes over.
    ReadMenuInput(Mode::Menu, 2);
    assert(!send(WM_KEYDOWN, VK_RETURN));
    input::NotePhysicalPad(0, {.connected = true, .buttons = input::kB});
    PressMenuButton(input::kX);
    SetGuideOpen(true);
    assert(input::Captured());
    for (int port : {0, 1}) {
        input::Pad pad{.connected = true, .buttons = input::kStart, .left_trigger = 255, .lx = 30000};
        hellboy::Pad(port, pad, true);
        assert(pad.connected && !pad.buttons && !pad.left_trigger && !pad.lx);
    }
    SetGuideOpen(false);
    assert(!input::Captured() && !NextPadPress() && !input::TakeKeystroke(stroke));
    assert(!input::Poll(0, true).buttons);

    // A sign-in keystroke must never become a binding or menu selection.
    ReadMenuInput(Mode::Capture, 3);
    SetGuideOpen(true);
    assert(!send(WM_KEYDOWN, 'Q') && !send(WM_KEYUP, 'Q'));
    SetGuideOpen(false);
    assert(!ReadMenuInput(Mode::Capture, 3).key && !input::TakeKeystroke(stroke));
    ReadMenuInput(Mode::Play, 0);
    assert(!send(WM_KEYDOWN, 'Q'));
    SetGuideOpen(false);  // ordinary frames keep newly queued game input
    assert(input::Poll(0, true).buttons == input::kX && NextPadPress() == 0x5802);
    assert(input::TakeKeystroke(stroke) && stroke.vk == 'Q');
    assert(!send(WM_KEYUP, 'Q') && !input::Poll(0, true).buttons);
    std::puts("PASS Guide shortcut, input handoff, raw and controller queues, binding isolation and resume");
}

static void TestAim() {
    using namespace hellboy;
    using namespace input;
    // Only Message reads the client size. No input is posted to the desktop.
    auto mouse = [](UINT msg, int x = 200, int y = 200) {
        Message(GetDesktopWindow(), msg, 0, MAKELPARAM(x, y), nullptr);
    };
    auto poll = [](bool consume = true) { return input::Poll(0, consume); };
    PPCContext ctx{};
    std::array<uint8_t, 2048> guest{};
    auto* base = guest.data();
    constexpr uint32_t camera = 512, device = 32, controls = 128;
    PPC_ST32(controls + 4, device);
    PPC_ST32(camera + 912, device);
    PPC_ST8(device, 1);
    ctx.r[30] = camera;
    ReadMenuInput(Mode::Play, 0);
    mouse(WM_MBUTTONDOWN);
    auto finisher = poll();
    assert(finisher.buttons == kB && !finisher.right_trigger && NextPadPress() == 0x5801);
    mouse(WM_MBUTTONUP);
    assert(!poll().buttons);
    mouse(WM_RBUTTONDOWN);
    auto pad = poll();
    auto aim = ReadMouseAim(0);
    assert(!pad.buttons && !pad.left_trigger && !pad.rx && !pad.ry && !NextPadPress());
    assert(aim.active && !aim.x && !aim.y && !ReadMouseAim(1).active);
    PPC_ST32(device + 4, 1);
    assert(!HellboyMouseCamera(ctx, base));
    PPC_ST32(device + 4, 0);
    ctx.r[30] = controls;
    HellboyMouseTarget(ctx, base);
    assert(PPC_LDF32(controls + 84) == 1.f);
    ctx.r[30] = camera;
    assert(HellboyMouseCamera(ctx, base) && PPC_LD8(camera + 660));
    mouse(WM_MOUSEMOVE, 240, 160);
    aim = ReadMouseAim(0);
    assert(aim.x > 0 && aim.y < 0 && !poll().ry && !poll().rx);
    assert(ReadMouseAim(0).x == aim.x && ReadMouseAim(0).y == aim.y);
    input::Pad stick{.rx = 21000};
    hellboy::Pad(0, stick, true);
    assert(stick.rx == 21000 && !ReadMouseAim(0).active);
    poll();
    assert(ReadMouseAim(0).active);
    mouse(WM_MOUSEMOVE, 160, 240);
    aim = ReadMouseAim(0);
    assert(aim.x < 0 && aim.y > 0);
    assert(HellboyMouseCamera(ctx, base));
    assert(PPC_LDF32(camera + 652) == aim.x && PPC_LDF32(camera + 656) == aim.y);
    mouse(WM_LBUTTONDOWN);
    mouse(WM_LBUTTONUP);
    assert(poll(false).left_trigger == 255);
    auto shot = poll();
    assert(shot.left_trigger == 255 && !shot.buttons && !NextPadPress());
    assert(!poll().left_trigger && ReadMouseAim(0).x == aim.x);
    mouse(WM_LBUTTONDOWN);
    assert(poll().left_trigger == 255);
    mouse(WM_RBUTTONUP);
    auto release = poll();
    assert(!release.ry && !release.rx && !release.left_trigger && !release.buttons && !ReadMouseAim(0).active);
    assert(!HellboyMouseCamera(ctx, base) && !PPC_LD8(camera + 660));
    assert(!PPC_LDF32(camera + 652) && !PPC_LDF32(camera + 656));
    PPC_STF32(camera + 652, .5f);
    assert(!HellboyMouseCamera(ctx, base) && PPC_LDF32(camera + 652) == .5f);
    mouse(WM_LBUTTONUP);
    mouse(WM_LBUTTONDOWN);
    assert(poll().buttons == kX && NextPadPress() == 0x5802);
    mouse(WM_RBUTTONDOWN);
    assert(!poll().left_trigger);
    mouse(WM_LBUTTONUP);
    mouse(WM_RBUTTONUP);
    mouse(WM_RBUTTONDOWN);
    mouse(WM_RBUTTONUP);
    assert(!ReadMouseAim(0).active && !poll().left_trigger);

    UpdateGameplayInput(true);
    mouse(WM_RBUTTONDOWN);
    mouse(WM_LBUTTONDOWN);
    mouse(WM_LBUTTONUP);
    auto pistol = poll();
    assert(pistol.buttons == kX && !pistol.ry && ReadMouseAim(0).active && !pistol.left_trigger);
    UpdateGameplayInput(false);
    mouse(WM_LBUTTONDOWN);
    Message(nullptr, WM_KILLFOCUS, 0, 0, nullptr);
    assert(!ReadMouseAim(0).active && !poll().left_trigger && !NextPadPress());
    mouse(WM_RBUTTONDOWN);
    SetGuideOpen(true);
    SetGuideOpen(false);
    assert(!ReadMouseAim(0).active);
    mouse(WM_RBUTTONDOWN);
    ReadMenuInput(Mode::Menu, 1);
    RECT client{};
    assert(GetClientRect(GetDesktopWindow(), &client));
    mouse(WM_RBUTTONDOWN, client.right / 2, client.bottom / 2);
    mouse(WM_RBUTTONUP);
    assert(ReadMenuInput(Mode::Menu, 1).back);
    ReadMenuInput(Mode::Play, 0);
    assert(!ReadMouseAim(0).active && !poll().left_trigger);
    std::puts("PASS mouse aim, movement, rapid fire, release, melee, DLC, focus, Guide and menu handoff");
}

static void TestSensitivity() {
    using namespace hellboy::bindings;
    auto travel = [] {
        RECT client{};
        assert(GetClientRect(GetDesktopWindow(), &client));
        auto x = client.right / 2, y = client.bottom / 2;
        auto send = [&](UINT msg, int delta) {
            hellboy::Message(GetDesktopWindow(), msg, 0, MAKELPARAM(x + delta, y), nullptr);
        };
        send(WM_RBUTTONDOWN, 0);
        send(WM_MOUSEMOVE, std::max(1L, client.bottom / 16));
        auto pad = input::Poll(0, true);
        auto aim = hellboy::ReadMouseAim(0);
        send(WM_RBUTTONUP, 0);
        assert(!pad.buttons && !pad.left_trigger && !pad.rx && !pad.ry);
        assert(aim.active && !hellboy::ReadMouseAim(0).active);
        return aim.x;
    };
    const float original = travel();
    assert(AimScale() == 1.f && original > 0);
    Open();
    SetSensitivity(0);
    assert(Dirty() && DraftSensitivity() == kMinSensitivity && travel() == original);
    Close();
    assert(!Dirty() && DraftSensitivity() == 100);
    Open();
    SetSensitivity(500);
    assert(DraftSensitivity() == kMaxSensitivity);
    SetSensitivity(198);
    fail = true;
    assert(!Apply() && DraftSensitivity() == 200 && Dirty() && travel() == original);
    fail = false;
    assert(Apply() && !Dirty() && travel() == original * 2 && saved["controls"]["mouse_sensitivity"] == 200);
    auto fast = saved;
    SetSensitivity(50);
    assert(Apply() && travel() == original / 2 && Press({'L'}).rx == 32767);
    Load(&fast);
    assert(AimScale() == 2.f && travel() > original);
    Defaults();
    assert(Dirty() && Apply() && travel() == original);
    for (const char* invalid : {"-1", "500", "true", "10000000000"}) {
        auto file = toml::parse(std::string("[controls]\nmouse_sensitivity = ") + invalid);
        Load(&file);
        assert(AimScale() == 1.f);
    }
    Close();
    std::puts("PASS mouse sensitivity range, motion, cancel, Apply, rollback, reload and Defaults");
}

static void TestManualShot() {
    using namespace hellboy;
    constexpr uint32_t camera = 128, pad = 32, player = 2048, shot = 64, locked = 50;
    std::array<uint8_t, 8704> guest{};
    auto* base = guest.data();
    PPCContext ctx{};
    ctx.r[28] = ctx.r[30] = camera;
    ctx.r[31] = player;
    ctx.r[1] = 1120;
    ctx.r[3] = ctx.r[1] + 320;
    ctx.r[4] = player + 3408;
    PPC_STF32(ctx.r[3], 250.f);
    PPC_STF32(ctx.r[3] + 4, -44.f);
    PPC_STF32(ctx.r[1] + 368, 1.f);
    PPC_STF32(player + 3408, 2250.f);
    PPC_STF32(player + 3420, 1.f);
    PPC_ST8(pad, 1);
    PPC_ST32(camera + 912, pad);
    PPC_ST32(player + 6452, pad);
    PPC_ST32(player + 3340, 0x1234);
    PPC_ST32(player + 3348, 0x5678);
    auto fire = [&](uint32_t shooter) {
        ctx.r[4] = shooter;
        ctx.r[6] = shot;
        PPC_STF32(shot, locked);
        HellboyManualShot(ctx, base);
        assert(ctx.r[6] == shot);
        return PPC_LDF32(shot);
    };
    auto automatic = toml::parse("[controls]\nmouse_auto_aim = true");
    bindings::Load(&automatic);
    ReadMenuInput(Mode::Play, 0);
    Message(GetDesktopWindow(), WM_RBUTTONDOWN, 0, MAKELPARAM(200, 200), nullptr);
    assert(HellboyMouseCamera(ctx, base));
    HellboyManualRange(ctx, base);
    assert(PPC_LDF32(player + 3408) == 2250.f);
    assert(!HellboyManualRay(ctx, base) && fire(player) == locked);
    toml::table manual;
    bindings::Load(&manual);
    ctx.r[28] = camera + 928;
    assert(!HellboyManualRay(ctx, base));
    ctx.r[28] = camera;
    PPC_ST8(camera + 648, 1);
    assert(!HellboyManualRay(ctx, base));
    PPC_ST8(camera + 648, 0);
    assert(HellboyManualRay(ctx, base));
    ctx.r[4] = player + 3408;
    HellboyManualRange(ctx, base);
    assert(PPC_LDF32(player + 3408) == 10250.f && PPC_LDF32(player + 3412) == -44.f);
    assert(PPC_LDF32(player + 3420) == 1.f);
    assert(PPC_LD32(player + 3340) == 0x1234 && PPC_LD32(player + 3348) == 0x5678);
    ctx.r[3] = 0;
    HellboyManualPoint(ctx, base);
    assert(fire(player) == 10250.f && PPC_LDF32(shot + 4) == -44.f);
    ctx.r[3] = 1;
    PPC_STF32(ctx.r[1] + 656, 1900.f);
    PPC_STF32(ctx.r[1] + 664, 180.f);
    HellboyManualPoint(ctx, base);
    PPC_STF32(player + 3408, 850.f); // Native adjustment after the camera hit.
    assert(fire(player + 1) == locked);
    assert(HellboyMouseCamera(ctx, base)); // Disposable Army advances the camera first.
    assert(fire(player) == 1900.f && fire(player) == 1900.f && PPC_LDF32(shot + 8) == 180.f);
    assert(PPC_LDF32(player + 3408) == 850.f);
    assert(PPC_LD32(player + 3340) == 0x1234 && PPC_LD32(player + 3348) == 0x5678);
    PPC_ST8(camera + 648, 1);
    assert(fire(player) == locked);
    PPC_ST8(camera + 648, 0);
    assert(HellboyMouseCamera(ctx, base) && fire(player) == locked);
    HellboyManualPoint(ctx, base);
    assert(fire(player) == 1900.f);
    bindings::Load(&automatic);
    assert(fire(player) == locked);
    bindings::Load(&manual);
    input::Pad stick{.ry = 25000};
    hellboy::Pad(0, stick, true);
    assert(fire(player) == locked);
    assert(!HellboyMouseCamera(ctx, base));
    input::Poll(0, true);
    assert(HellboyMouseCamera(ctx, base) && fire(player) == locked);
    assert(HellboyManualRay(ctx, base));
    ctx.r[4] = player + 3408;
    ctx.r[3] = ctx.r[1] + 320;
    HellboyManualRange(ctx, base);
    ctx.r[3] = 1;
    HellboyManualPoint(ctx, base);
    Message(GetDesktopWindow(), WM_RBUTTONUP, 0, MAKELPARAM(200, 200), nullptr);
    assert(fire(player) == locked && !HellboyMouseCamera(ctx, base));
    input::Pad controller{.connected = true, .left_trigger = 255};
    hellboy::Pad(0, controller, true);
    assert(!bindings::AutoAim() && !HellboyMouseCamera(ctx, base) && !HellboyManualRay(ctx, base));
    assert(controller.left_trigger == 255 && fire(player) == locked);
    std::puts("PASS manual fire, unchanged highlights, dual shots, camera freeze, ownership and release");
}

static void TestAutoAim() {
    using namespace hellboy::bindings;
    auto legacy = toml::parse("[controls]\nmouse_sensitivity = 125\naim = 5");
    Load(&legacy);
    assert(!AutoAim());
    Open();
    ToggleAutoAim();
    assert(Dirty() && DraftAutoAim() && !AutoAim());
    Close();
    assert(!Dirty() && !DraftAutoAim() && !AutoAim());
    Open();
    ToggleAutoAim();
    fail = true;
    assert(!Apply() && Dirty() && DraftAutoAim() && !AutoAim());
    fail = false;
    assert(Apply() && !Dirty() && AutoAim() && saved["controls"]["mouse_auto_aim"] == true);
    auto automatic = saved;
    Defaults();
    assert(Dirty() && !DraftAutoAim() && AutoAim());
    assert(Apply() && !AutoAim() && saved["controls"]["mouse_auto_aim"] == false);
    Close();
    Load(&automatic);
    assert(AutoAim() && DraftAutoAim() && AimScale() == 1.25f && Snapshot()[kAim] == VK_XBUTTON1);
    auto invalid = toml::parse("[controls]\nmouse_auto_aim = 0");
    Load(&invalid);
    assert(!AutoAim());
    std::puts("PASS mouse auto aim, cancel, Apply, rollback, Defaults, reload and legacy settings");
}

// Each option starts in a fresh process, matching the launcher's per-game flag.
static void TestIntro(std::string_view interrupt) {
    using namespace hellboy;
    ReadMenuInput(Mode::Menu, 1);
    const char* flag = std::getenv("XEX_SKIP_INTRO");
    if (!flag || std::string_view(flag) != "1") {
        assert(!UpdateIntro("UIScreenVideoKonami", true, false, 1, 1));
        assert(!UpdateIntro("UIScreenStart", true, false, 1, 1));
        assert(!input::Poll(0, true).buttons);
        std::puts("PASS direct start or disabled Skip intro");
        return;
    }
    uint32_t screen = 0;
    for (auto logo : {"UIScreenVideoKonami", "UIScreenVideoRevolution", "UIScreenVideoKrome"}) {
        ReadMenuInput(Mode::Menu, ++screen);
        assert(!UpdateIntro(logo, false, false, 1, 1));
        assert(!UpdateIntro(logo, true, false, .5f, 1));
        assert(!input::Poll(0, true).buttons);
        assert(UpdateIntro(logo, true, false, .55f, 1));
        assert(input::Poll(0, false).buttons == input::kStart);
        if (!interrupt.empty()) {
            if (interrupt == "modal") assert(!UpdateIntro(logo, true, true, 1, 1));
            else if (interrupt == "guide") { SetGuideOpen(true); SetGuideOpen(false); }
            else if (interrupt == "key") {
                Message(nullptr, WM_KEYDOWN, VK_UP, 0, nullptr);
                assert(input::Poll(0, true).buttons == input::kDpadUp);
                Message(nullptr, WM_KEYUP, VK_UP, 0, nullptr);
            } else if (interrupt == "pad") {
                input::Pad p{.connected = true, .buttons = input::kB};
                hellboy::Pad(0, p, true);
                assert(p.buttons == input::kB);
            } else {
                ReadMenuInput(Mode::Menu, ++screen);
                assert(!UpdateIntro(interrupt, true, false, 1, 1));
            }
            assert(!input::Poll(0, true).buttons && !UpdateIntro("UIScreenStart", true, false, 1, 1));
            std::printf("PASS Skip intro cancelled by %.*s\n", int(interrupt.size()), interrupt.data());
            return;
        }
        assert(input::Poll(0, true).buttons == input::kStart);
        assert(!UpdateIntro(logo, true, false, 2, 1) && !input::Poll(0, true).buttons);
    }
    assert(!UpdateIntro("UIScreenCopyright", true, false, 20, 1));
    assert(!UpdateIntro("", false, false, 20, 1));
    ReadMenuInput(Mode::Title, ++screen);
    assert(!UpdateIntro("UIScreenStart", true, false, 1, 2));
    assert(UpdateIntro("UIScreenStart", true, false, 1, 1));
    assert(input::Poll(0, true).buttons == input::kStart && !input::Poll(0, true).buttons);
    assert(!UpdateIntro("UIScreenStart", true, false, 1, 1));
    assert(!UpdateIntro("UIScreenVideoKonami", true, false, 1, 1));
    std::puts("PASS Skip intro timing, legal notice, one Start per logo and title, no reactivation");
}

int main(int argc, char** argv) {
    TestIntro(argc > 1 ? argv[1] : "");
    hellboy::ReadMenuInput(hellboy::Mode::Play, 0);
    TestMenuInput();
    TestGuideInput();
    TestAim();
    TestSensitivity();
    TestManualShot();
    TestAutoAim();
    for (input::Pad analog : {input::Pad{.left_trigger = 70}, input::Pad{.right_trigger = 100},
                              input::Pad{.rx = -23000}, input::Pad{.ry = 18000}}) {
        input::Poll(0, true);
        hellboy::Message(nullptr, WM_KEYDOWN, 'W', 0, nullptr);
        hellboy::Message(nullptr, WM_KEYUP, 'W', 0, nullptr);
        assert(hellboy::PcPrompts());
        hellboy::Pad(0, analog, true);
        assert(!hellboy::PcPrompts());
    }
    using namespace hellboy::bindings;
    using namespace input;
    auto keyboard = Press({'W', 'A', 'K', 'L', 'E', 'F', 'Q', VK_RETURN, VK_SPACE, VK_SHIFT});
    assert(keyboard.buttons == (kA | kX | kY | kStart));
    assert(keyboard.lx == -32767 && keyboard.ly == 32767 && keyboard.rx == 32767 && keyboard.ry == -32767);
    assert(keyboard.left_trigger == 255 && keyboard.right_trigger == 255);
    auto mixed = Press({'A', 'D', VK_LBUTTON, VK_RBUTTON, VK_MBUTTON}, {.buttons = kStart, .lx = 456});
    assert(mixed.buttons == (kX | kB | kStart) && mixed.lx == 456 && !mixed.right_trigger);
    assert(!Press({VK_ESCAPE}).buttons);  // input.cpp owns Escape to pause.
    auto checkCombat = [] {
        assert(Press({'F'}).buttons == kY && !Press({'F'}).right_trigger);
        assert(!Press({'E'}).buttons && Press({'E'}).right_trigger == 255);
        assert(Press({VK_MBUTTON}).buttons == kB && !Press({VK_MBUTTON}).right_trigger);
        assert(!Press({VK_CONTROL}).buttons && Press({VK_CONTROL}).right_trigger == 255);
    };
    checkCombat();
    assert(Press({'T', 'R', 'G', 'Z', 'C', VK_UP, VK_DOWN, VK_LEFT, VK_RIGHT}).buttons ==
           (kBack | kLeftShoulder | kRightShoulder | kLeftThumb | kRightThumb | kDpadUp | kDpadDown | kDpadLeft | kDpadRight));

    auto legacy = toml::parse("[controls]\ny_alt = 2\nx_alt = 1\ny = 69\nb = 70\nright_trigger = 17\nright_trigger_alt = 4");
    Load(&legacy);
    assert(Snapshot()[kAim] == VK_RBUTTON && !Press({VK_RBUTTON}).buttons);
    checkCombat();
    auto previous = toml::parse("[controls]\naim = 2\ny = 69\nb = 70\nright_trigger = 17\nright_trigger_alt = 4\nmouse_sensitivity = 65\nx = 85");
    Load(&previous);
    checkCombat();
    assert(Press({'U'}).buttons == kX && AimScale() == .65f);
    previous["controls"].as_table()->insert_or_assign("b", 0);
    Load(&previous);
    assert(!Snapshot()[11] && Press({'E'}).buttons == kY && Press({VK_MBUTTON}).right_trigger == 255);
    Open();
    assert(Bind(11, 'F') && Apply());
    Close();
    auto restored = saved;
    Load(&restored);
    assert(Press({'E'}).buttons == kY && Press({'F'}).buttons == kB && Press({VK_MBUTTON}).right_trigger == 255);
    std::puts("PASS combat defaults, old layout migration, custom keys, unbind and intentional restoration");
    auto custom = toml::parse("[controls]\ny_alt = 5\nleft_trigger = 2");
    Load(&custom);
    assert(!Snapshot()[kAim] && Press({VK_XBUTTON1}).buttons == kY && Press({VK_RBUTTON}).left_trigger == 255);
    Load(&legacy);
    Open();
    for (int i = 0; i < kRows; ++i) assert(*Label(i) && !Value(i).empty());
    assert(!Bind(-1, 'U') && !Bind(kRows, 'U') && !Bind(8, -1) && !Bind(8, 256));
    assert(!Bind(8, VK_ESCAPE) && !Bind(8, VK_F3) && !Bind(8, VK_F10) && !Dirty());
    assert(Bind(8, 'F') && Dirty() && Value(9) == "Q" && Press({'Q'}).buttons == kX);
    Close();
    assert(!Dirty() && !Apply() && !Bind(8, 0));
    Open();
    assert(Bind(8, 'F') && Bind(24, 0) && Bind(25, VK_XBUTTON1) && Bind(26, VK_XBUTTON2));
    assert(Bind(kAim, 'U'));
    fail = true;
    assert(!Apply() && Dirty() && !Status().empty() && Press({'Q'}).buttons == kX);
    fail = false;
    assert(Apply() && !Dirty() && Press({'Q'}).buttons == kY);
    assert(!Press({VK_LBUTTON, 0}).buttons && Press({VK_XBUTTON1}).buttons == kY);
    assert(Press({VK_XBUTTON2}).right_trigger == 255);
    assert(saved["controls"]["x"] == int('F') && saved["controls"]["x_alt"] == 0);
    assert(saved["controls"]["aim"] == int('U'));
    auto pre = saved;
    Defaults();
    assert(Dirty() && Apply() && Press({'Q'}).buttons == kX);
    Load(&pre);
    Save(&saved);
    assert(pre == saved);

    auto invalid = toml::parse("[controls]\nx = 85\ny = 85\nleft = -4\nright = 9999999999\na = true\nb = 27");
    Load(&invalid);
    assert(Press({'U'}).buttons == kX && Press({'F'}).buttons == kY);
    assert(Press({'A'}).lx == -32767 && Press({'D'}).lx == 32767 && Press({VK_MBUTTON, VK_SPACE}).buttons == (kB | kA));
    Close();
    std::puts("PASS menu input, focus, single presses, capture, controller merge and binding persistence");
}
