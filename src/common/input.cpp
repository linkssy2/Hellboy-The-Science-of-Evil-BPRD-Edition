#include "input.h"
#include "bindings.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <imgui.h>
#include "app/app.h"
#include "core/input.h"

#define WIN32_LEAN_AND_MEAN
#ifdef _WIN32
#include <windows.h>
#else
#include "app/host_window.h"
#endif

namespace hellboy {
namespace {
// Window events, XInput polls and guest UI ticks run at different rates.
using Keys = std::array<bool, 256>;
Keys held{}, pressed{};
MenuInput pending;
Mode mode = Mode::Play;
uint32_t screen = 0;
uint32_t controller = 0;
uint16_t pointerPress = 0;
int wheelDelta = 0;
std::atomic<bool> pc{true}, guideOpen{false}, menuCursor{false};
constexpr uint32_t refreshCursor = WM_APP + 0x48;

// 82264380 projects the targeting ray over 70% of the 1280x720 canvas.
// Keep fractional motion and stop at each edge without accumulating overshoot.
struct Aim {
    bool held = false, raw = false, shot = false, stick = false;
    float x = 0, y = 0, scale = 1;

    void Move(float dx, float dy) {
        x = std::clamp(x + dx * scale, -448.f, 448.f);
        y = std::clamp(y + dy * scale, -252.f, 252.f);
    }
} aim;
bool disposableArmy = false;
#ifdef _WIN32
bool rawMouse = false;
#endif

// Menu ticks and Guide draws can both happen off the window thread.
void RefreshCursor() {
#ifdef _WIN32
    if (auto hwnd = static_cast<HWND>(app::Window())) PostMessageW(hwnd, refreshCursor, 0, 0);
#else
    app::PostHostMessage(static_cast<app::HostWindow>(app::Window()), refreshCursor, 0, 0);
#endif
}

void UsePc(bool active) {
    if (pc.exchange(active) != active) RefreshCursor();
}

// Menu changes clear pending input. Keep a separate screen position so a
// stationary WM_MOUSEMOVE after a focus or layout change cannot steal the pad.
#ifdef _WIN32
POINT lastPointer{};
bool pointerKnown = false;
bool MouseMoved(HWND hwnd, intptr_t lp) {
    POINT point{short(LOWORD(lp)), short(HIWORD(lp))};
    if (!hwnd || hwnd != GetFocus() || !ClientToScreen(hwnd, &point)) return false;
    const bool moved = !pointerKnown || lastPointer.x != point.x || lastPointer.y != point.y;
    lastPointer = point;
    pointerKnown = true;
    return moved;
}

// Window thread only. LoadCursor returns shared handles owned by Windows.
HCURSOR menuPointer = nullptr;
HCURSOR ClientCursor(HWND hwnd, bool releasing = false) {
    if (releasing || hwnd != GetFocus() || hwnd != GetForegroundWindow()) return LoadCursor(nullptr, IDC_ARROW);
    if (!pc.load() || (!menuCursor.load() && !guideOpen.load())) return nullptr;
    if (!menuPointer) {
        HIGHCONTRASTW hc{sizeof(hc)};
        if (SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(hc), &hc, 0) && !(hc.dwFlags & HCF_HIGHCONTRASTON))
            menuPointer = LoadCursorW(GetModuleHandleW(nullptr), L"RIGHTHAND");
        if (!menuPointer) menuPointer = LoadCursor(nullptr, IDC_ARROW);
    }
    return menuPointer;
}

#else
struct Point { int x, y; };
bool MouseMoved(app::HostWindow hwnd, intptr_t lp) {
    static intptr_t last = -1;
    return hwnd && hwnd == app::FocusedWindow() && std::exchange(last, lp) != lp;
}
#endif

// One optional Start press per startup screen. Never carry a press into a
// dialog or repeat the sequence when the player returns to the title.
struct Intro {
    bool armed;
    unsigned last = 0;
    bool queued = false;
    explicit Intro(const char* flag) : armed(flag && std::string_view(flag) == "1") {}
    void Cancel() { armed = queued = false; }
} intro(std::getenv("XEX_SKIP_INTRO"));

bool Captured() {
    return input::Captured() || (ImGui::GetCurrentContext() &&
           (ImGui::GetIO().WantCaptureKeyboard || ImGui::GetIO().WantTextInput));
}

void Clear() {
    held = pressed = {};
#ifndef _WIN32
    if (aim.held) RefreshCursor();
#endif
    aim = {};
    pending = {};
    pointerPress = 0;
    intro.queued = false;
    wheelDelta = 0;
    input::ClearKeyboardPad();
}

uint16_t Navigation(const Keys& k) {
    using namespace input;
    uint16_t b = 0;
    if (k[VK_UP] || k['W']) b |= kDpadUp;
    if (k[VK_DOWN] || k['S']) b |= kDpadDown;
    if (k[VK_LEFT] || k['A']) b |= kDpadLeft;
    if (k[VK_RIGHT] || k['D']) b |= kDpadRight;
    if (k[VK_RETURN] || k[VK_SPACE]) b |= mode == Mode::Title ? kStart : kA;
    if (k[VK_ESCAPE] || k[VK_BACK] || k['F']) b |= mode == Mode::Pause ? kStart : kB;
    if (k['Q']) b |= kX;
    if (k['E']) b |= kY;
    if (k['R']) b |= kLeftShoulder;
    if (k['G']) b |= kRightShoulder;
    if (k['T']) b |= kBack;
    return b;
}

void Merge(input::Pad& pad, const Keys& keys) {
    if (mode == Mode::Play) {
        bindings::Merge(pad, keys);
        if (aim.shot) pad.left_trigger = 255;
        if (keys[VK_ESCAPE]) pad.buttons |= input::kStart;
    } else {
        pad.buttons |= Navigation(keys);
        if (keys[VK_SHIFT] || keys[VK_PRIOR]) pad.left_trigger = 255;
        if (keys[VK_CONTROL] || keys[VK_NEXT] || keys[VK_TAB]) pad.right_trigger = 255;
    }
}

uint32_t PadActivity(const input::Pad& pad, int threshold) {
    uint32_t buttons = pad.buttons;
    if (pad.ly > threshold) buttons |= input::kDpadUp;
    if (pad.ly < -threshold) buttons |= input::kDpadDown;
    if (pad.lx < -threshold) buttons |= input::kDpadLeft;
    if (pad.lx > threshold) buttons |= input::kDpadRight;
    return buttons | (pad.left_trigger > 30 ? 1u << 16 : 0) |
           (pad.right_trigger > 30 ? 1u << 17 : 0) |
           (std::abs(pad.rx) > 12000 || std::abs(pad.ry) > 12000 ? 1u << 18 : 0);
}
}  // namespace

// The SDK reads this from guest threads, including inside both keystroke locks.
bool GuideOpen() { return guideOpen.load(); }

void ObserveGuidePad(int port, const input::Pad& pad) {
    // Guest polls are neutral while the Guide owns input. The host also
    // sees its opening button (0x0400) before the Guide takes ownership.
    static uint32_t previous[app::kPorts]{};
    if (port < 0 || port >= app::kPorts) return;
    const auto activity = PadActivity(pad, 16383);  // Guide uses half stick travel.
    const auto edges = activity & ~previous[port];
    previous[port] = activity;
    if ((edges & 0x0400) || (GuideOpen() && edges)) UsePc(false);
}

void SetMenuCursor(std::string_view name) {
    const bool show = !name.empty() && !name.starts_with("UIScreenVideo") &&
                      name != "UIScreenCopyright" && name != "UIScreenWaiting";
    if (menuCursor.exchange(show) != show) RefreshCursor();
}

void SetGuideOpen(bool open) {
    if (guideOpen.exchange(open) == open) return;
    RefreshCursor();
    // The Guide keeps ownership until the closing input is released. Discard
    // pending clicks, binding captures and both guest keystroke queues on entry.
    controller = 0;
    Clear();
    if (open) {
        intro.Cancel();
        input::NoteKey(WM_CANCELMODE, 0, 0);
    }
}

bool UpdateIntro(std::string_view name, bool ready, bool modal, float movieTime, uint32_t titleState) {
    std::lock_guard lock(app::UiLock());
    if (modal) intro.Cancel();
    if (!intro.armed || name.empty() || name == "UIScreenCopyright") return false;
    const unsigned stage = name == "UIScreenVideoKonami" ? 1 : name == "UIScreenVideoRevolution" ? 2 :
                           name == "UIScreenVideoKrome" ? 3 : name == "UIScreenStart" ? 4 : 0;
    if (!stage || stage < intro.last) intro.Cancel();
    // Video update 823CF724 accepts Start only after 0.5 s. ScreenStart
    // checks Start only in state 1 at 823CEBFC, before any profile prompt.
    if (!intro.armed || stage == intro.last || !ready || Captured() ||
        !(stage == 4 ? titleState == 1 : movieTime > .5f)) return false;
    intro.last = stage;
    intro.armed = stage != 4;
    intro.queued = true;
    return true;
}

bool UpdateGameplayInput(bool lobster) {
    std::lock_guard lock(app::UiLock());
    disposableArmy = lobster;
    return mode == Mode::Play;
}

MouseAim ReadMouseAim(uint32_t port) {
    std::lock_guard lock(app::UiLock());
    if (!aim.held || aim.stick || port >= app::kPorts || int(port) != input::KeyboardPort() ||
        mode != Mode::Play || Captured()) return {};
    return {aim.x / 448.f, aim.y / 252.f, true};
}

bool PcPrompts() {
    std::lock_guard lock(app::UiLock());
    return pc.load() && input::KeyboardPort() >= 0;
}

// Deliver one edge through the same poll as a keystroke. The UI may run
// nested updates during a transition, but it samples this port just once.
void PressMenuButton(uint16_t button) {
    std::lock_guard lock(app::UiLock());
    pointerPress = button;
}

MenuInput ReadMenuInput(Mode next, uint32_t owner) {
    std::lock_guard lock(app::UiLock());
    if (screen != owner || mode != next || Captured()) Clear();
    mode = next;
    screen = owner;
    auto result = pending;
    pending = {};
    pending.x = result.x;
    pending.y = result.y;
    pending.held = result.held;
    return result;
}

bool Message(void* window, uint32_t msg, uintptr_t wp, intptr_t lp, intptr_t* result) {
#ifdef _WIN32
    auto hwnd = static_cast<HWND>(window);
    if (hwnd && msg == WM_SETCURSOR && wp == uintptr_t(hwnd) && LOWORD(lp) == HTCLIENT) {
        SetCursor(ClientCursor(hwnd));
        if (result) *result = TRUE;
        return true;
    }
    if (msg == WM_SETTINGCHANGE) menuPointer = nullptr;
    if (msg == WM_SETFOCUS) {
        pointerKnown = GetCursorPos(&lastPointer);
        if (hwnd && !rawMouse) {
            RAWINPUTDEVICE mouse{1, 2, 0, hwnd};
            rawMouse = RegisterRawInputDevices(&mouse, 1, sizeof(mouse)) != FALSE;
        }
    }
    if (msg == WM_DESTROY && rawMouse) {
        RAWINPUTDEVICE mouse{1, 2, RIDEV_REMOVE, nullptr};
        RegisterRawInputDevices(&mouse, 1, sizeof(mouse));
        rawMouse = false;
    }
    if (hwnd && (msg == refreshCursor || msg == WM_SETTINGCHANGE || msg == WM_SETFOCUS ||
                 msg == WM_KILLFOCUS || msg == WM_DESTROY)) {
        // Also refresh a stationary pointer. Leave the desktop and resize borders alone.
        POINT point{};
        RECT client{};
        if (GetCursorPos(&point) && WindowFromPoint(point) == hwnd && ScreenToClient(hwnd, &point) &&
            GetClientRect(hwnd, &client) && PtInRect(&client, point))
            SetCursor(ClientCursor(hwnd, msg == WM_KILLFOCUS || msg == WM_DESTROY));
        if (msg == refreshCursor) {
            if (result) *result = 0;
            return true;
        }
    }
#else
    auto hwnd = static_cast<app::HostWindow>(window);
    if (hwnd && (msg == refreshCursor || msg == WM_SETFOCUS || msg == WM_KILLFOCUS || msg == WM_DESTROY)) {
        const bool focused = hwnd == app::FocusedWindow() && msg != WM_KILLFOCUS && msg != WM_DESTROY;
        const bool menu = pc.load() && (menuCursor.load() || guideOpen.load());
        app::SetPointer(hwnd, focused, menu, aim.held && !menu, msg == WM_DESTROY);
        if (msg == refreshCursor) return true;
    }
#endif
    // ImGui already received the Guide shortcut. Keep it out of the Windows
    // system menu, the guest keyboard queue and the binding editor.
    if (wp == VK_F10 && (msg == WM_KEYDOWN || msg == WM_KEYUP || msg == WM_SYSKEYDOWN || msg == WM_SYSKEYUP)) {
        if ((msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) && !(lp & (1L << 30))) UsePc(true);
        if (result) *result = 0;
        return true;
    }
    const bool lost = msg == WM_KILLFOCUS || (msg == WM_ACTIVATE && LOWORD(wp) == WA_INACTIVE) ||
                      (msg == WM_ACTIVATEAPP && !wp) || msg == WM_DESTROY || msg == WM_CANCELMODE;
    const bool mouse = msg >= WM_MOUSEMOVE && msg <= WM_XBUTTONUP;
    if (!lost && !mouse && msg != WM_INPUT && msg != WM_KEYDOWN && msg != WM_KEYUP && msg != WM_SYSKEYUP) return false;
    std::lock_guard lock(app::UiLock());
    if (msg == WM_INPUT && !aim.held) return false;
    const int port = input::KeyboardPort();
    const bool mouseDown = msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN || msg == WM_MBUTTONDOWN || msg == WM_XBUTTONDOWN;
    const bool moved = msg == WM_MOUSEMOVE && MouseMoved(hwnd, lp);
    if (msg == WM_KEYDOWN || msg == WM_MOUSEWHEEL || mouseDown) intro.Cancel();
    // The Guide receives its mouse and keyboard events before guest capture.
    if ((port >= 0 || GuideOpen()) && (moved || mouseDown || msg == WM_MOUSEWHEEL ||
        (msg == WM_KEYDOWN && !(lp & (1L << 30))))) UsePc(true);
    if (lost || port < 0 || Captured() || (mouse && ImGui::GetCurrentContext() && ImGui::GetIO().WantCaptureMouse)) {
        Clear();
        return false;
    }
    if (msg == WM_INPUT) {
#ifdef _WIN32
        if (hwnd == GetFocus()) {
            RAWINPUT raw{};
            UINT size = sizeof(raw);
            if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lp), RID_INPUT, &raw, &size, sizeof(RAWINPUTHEADER)) == sizeof(raw) &&
                raw.header.dwType == RIM_TYPEMOUSE && !(raw.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE)) {
                aim.raw = true;
                aim.Move(float(raw.data.mouse.lLastX), float(raw.data.mouse.lLastY));
            }
        }
#else
        if (lp && hwnd && hwnd == app::FocusedWindow()) {
            const auto* delta = reinterpret_cast<const float*>(lp);
            aim.raw = true;
            aim.Move(delta[0], delta[1]);
        }
#endif
        return false;
    }

    bool down = msg == WM_KEYDOWN;
    if (mouse) {
#ifdef _WIN32
        POINT point{short(LOWORD(lp)), short(HIWORD(lp))};
        RECT client{};
        if (msg == WM_MOUSEWHEEL && !ScreenToClient(hwnd, &point)) return false;
        if (!GetClientRect(hwnd, &client)) return false;
#else
        Point point{short(LOWORD(lp)), short(HIWORD(lp))};
        app::HostRect client{};
        if (!app::ClientRect(hwnd, &client)) return false;
#endif
        const auto view = app::GuestViewport(float(client.right), float(client.bottom));
        if (view.width <= 0 || view.height <= 0) return false;
        float x = (point.x - view.x) * 1280 / view.width;
        float y = (point.y - view.y) * 720 / view.height;
        if (msg == WM_MOUSEMOVE && aim.held && !aim.raw && pending.x >= 0 && pending.y >= 0)
            aim.Move(x - pending.x, y - pending.y);
        if (moved) pending.moved = true;
        pending.x = x;
        pending.y = y;
        down = mouseDown;
        if (mode != Mode::Play && mode != Mode::Capture) {
            if (msg == WM_LBUTTONUP) pending.held = false;
            if (x < 0 || x >= 1280 || y < 0 || y >= 720) return false;
            if (msg == WM_LBUTTONDOWN) {
                pending.click = pending.held = true;
                pending.clickX = x;
                pending.clickY = y;
            }
            if (msg == WM_RBUTTONDOWN) pending.back = true;
            if (msg == WM_MOUSEWHEEL) {
                wheelDelta += short(HIWORD(wp));
                pending.wheel += wheelDelta / WHEEL_DELTA;
                wheelDelta %= WHEEL_DELTA;
            }
            return false;
        }
        switch (msg) {
        case WM_LBUTTONDOWN: case WM_LBUTTONUP: wp = VK_LBUTTON; break;
        case WM_RBUTTONDOWN: case WM_RBUTTONUP: wp = VK_RBUTTON; break;
        case WM_MBUTTONDOWN: case WM_MBUTTONUP: wp = VK_MBUTTON; break;
        case WM_XBUTTONDOWN: case WM_XBUTTONUP: wp = HIWORD(wp) == XBUTTON1 ? VK_XBUTTON1 : VK_XBUTTON2; break;
        default: return false;
        }
    } else if (down && (lp & (1L << 30))) return false;

    if (wp >= held.size()) return false;
    if (mode == Mode::Capture) {
        if (down && !pending.key) pending.key = int(wp);
        return false;
    }
    if (mode == Mode::Edit) {
        if (down) {
            // Each press is an edge. Confirming while Down is held must not move again.
            Keys edge{};
            edge[wp] = true;
            pending.buttons |= Navigation(edge);
            if (wp == VK_PRIOR) pending.buttons |= input::kLeftShoulder;
            if (wp == VK_NEXT || wp == VK_TAB) pending.buttons |= input::kRightShoulder;
        }
        return false;
    }
    if (mode == Mode::Play) {
        const auto keys = bindings::Snapshot();
        if (wp && wp == keys[bindings::kAim]) {
            aim.held = down;
#ifndef _WIN32
            RefreshCursor();
#endif
            if (down) aim.scale = bindings::AimScale();
            aim.raw = false;
            aim.x = aim.y = 0;
            return false;
        }
        // Decide on button-down only. A held shot must never turn into a punch on release.
        if (down && aim.held && !disposableArmy && wp && wp == keys[bindings::kAttackAlt]) {
            aim.shot = true;
            return false;
        }
    }
    held[wp] = down;
    if (down) pressed[wp] = true;
    input::Pad state;
    Merge(state, held);
    input::NoteKeyboardPadButtons(port, state.buttons);
    return false;
}

void Pad(int port, input::Pad& pad, bool consume) {
    if (port < 0) return;
    std::lock_guard lock(app::UiLock());
    if (GuideOpen()) {
        // The Guide can take ownership between the SDK poll and this callback.
        pad = {.connected = pad.connected};
        return;
    }
    const int keyboard = input::KeyboardPort();
    if (port != (keyboard >= 0 ? keyboard : 0)) return;
    if (Captured()) {
        Clear();
        return;
    }
    if (consume) {
        // Count analog edges for prompt changes without injecting them into menu navigation.
        const uint32_t activity = PadActivity(pad, 18000);
        if (activity) intro.Cancel();
        const auto edges = activity & ~controller;
        if (edges) UsePc(false);
        if (mode == Mode::Edit || mode == Mode::Capture) pending.buttons |= uint16_t(edges);
        controller = activity;
    }
    if (mode == Mode::Edit || mode == Mode::Capture) {
        pad = {.connected = pad.connected};
    } else if (port == keyboard) {
        Keys keys = held;
        for (unsigned i = 0; i < keys.size(); ++i) keys[i] |= pressed[i];
        Merge(pad, keys);
        pad.buttons |= pointerPress;
        if (consume) {
            aim.stick = std::abs(pad.rx) > 8689 || std::abs(pad.ry) > 8689;
            pressed = {};
            aim.shot = false;
            pointerPress = 0;
        }
    }
    if (intro.queued && pad.connected) {
        pad.buttons |= input::kStart;
        if (consume) intro.queued = false;
    }
}
}  // namespace hellboy
