#include <array>
#include <atomic>

#include "core/input.h"
#include "xam/xam.h"

namespace kernel {

using namespace xam;

namespace {

constexpr uint32_t kPorts = 4;
constexpr uint32_t kAnyUser = 0xFF;
// XINPUT_CAPABILITIES: Type, SubType, Flags, Gamepad, Vibration
constexpr uint8_t kDevTypeGamepad = 1;
constexpr uint8_t kDevSubtypeGamepad = 1;
constexpr uint32_t kCapsGamepad = 0x4;
constexpr uint32_t kCapsVibration = 0x10;
// XINPUT_STATE: PacketNumber, Gamepad
constexpr uint32_t kStateGamepad = 0x4;
// XINPUT_KEYSTROKE: VirtualKey, Unicode, Flags, UserIndex, HidCode
constexpr uint32_t kKeystrokeFlags = 0x4;
constexpr uint32_t kKeystrokeUser = 0x6;
constexpr uint32_t kKeystrokeHid = 0x7;
constexpr uint32_t kFlagGamepad = 0x1;
constexpr uint32_t kFlagKeyboard = 0x2;  // XINPUT_FLAG_KEYBOARD
constexpr uint32_t kFlagAnyUser = 0x40000000;

// a user index names a port; any user is the first controller plugged in
int PortOf(uint32_t user) {
    if (user < kPorts) return int(user);
    if (user != kAnyUser) return -1;
    for (uint32_t p = 0; p < kPorts; p++)
        if (input::Poll(int(p)).connected) return int(p);
    return -1;
}

// XINPUT_GAMEPAD: buttons, triggers, then the sticks
void PutGamepad(uint32_t va, const input::Pad& p) {
    W16(va, p.buttons);
    W8(va + 2, p.left_trigger);
    W8(va + 3, p.right_trigger);
    W16(va + 4, uint16_t(p.lx));
    W16(va + 6, uint16_t(p.ly));
    W16(va + 8, uint16_t(p.rx));
    W16(va + 10, uint16_t(p.ry));
}

bool SamePad(const input::Pad& a, const input::Pad& b) {
    return a.buttons == b.buttons && a.left_trigger == b.left_trigger && a.right_trigger == b.right_trigger &&
           a.lx == b.lx && a.ly == b.ly && a.rx == b.rx && a.ry == b.ry;
}

// the packet number moves on when the report changes
std::array<input::Pad, kPorts> g_last;
std::array<uint32_t, kPorts> g_packet = {};

}  // namespace

// (user, flags, capabilities out)
XAM_EXPORT(0x190, XamInputGetCapabilities) {
    int port = PortOf(a[0]);
    if (port < 0 || !input::Poll(port).connected) return kErrorDeviceNotConnected;
    uint32_t c = a[2];
    std::memset(HostPtr(c), 0, 0x14);
    W8(c, kDevTypeGamepad);
    W8(c + 1, kDevSubtypeGamepad);
    input::Pad full;
    full.buttons = 0xF3FF;
    full.left_trigger = 0xFF;
    full.right_trigger = 0xFF;
    full.lx = 0x7FFF;
    full.ly = 0x7FFF;
    full.rx = 0x7FFF;
    full.ry = 0x7FFF;
    PutGamepad(c + kCapsGamepad, full);
    W16(c + kCapsVibration, 0xFFFF);
    W16(c + kCapsVibration + 2, 0xFFFF);
    return kErrorSuccess;
}

// (user, flags, state out)
XAM_EXPORT(0x191, XamInputGetState) {
    int port = PortOf(a[0]);
    if (port < 0) return kErrorDeviceNotConnected;
    input::Pad p = input::Poll(port, true);
    if (!p.connected) return kErrorDeviceNotConnected;
    if (!SamePad(p, g_last[port])) {
        g_last[port] = p;
        g_packet[port]++;
    }
    W32(a[2], g_packet[port]);
    PutGamepad(a[2] + kStateGamepad, p);
    return kErrorSuccess;
}

// (user, flags, XINPUT_VIBRATION: left and right motor speed)
XAM_EXPORT(0x192, XamInputSetState) {
    int port = PortOf(a[0]);
    if (port < 0 || !input::Poll(port).connected) return kErrorDeviceNotConnected;
    input::Rumble(port, R16(a[2]), R16(a[2] + 2));
    return kErrorSuccess;
}

// (user index in and out, flags, keystroke out)
XAM_EXPORT(0x198, XamInputGetKeystrokeEx) {
    const uint32_t user = R32(a[0]);
    const bool any = (a[1] & kFlagAnyUser) || user == kAnyUser;
    if (!any && user >= kPorts) return kErrorDeviceNotConnected;
    int port = any ? -1 : int(user);
    input::Keystroke k;
    input::KeyResult result = input::KeyResult::Disconnected;
    const bool gamepad = (a[1] & kFlagGamepad) || !(a[1] & 0xFF);
    if (gamepad) result = input::TakePadKeystroke(port, k);
    if (result != input::KeyResult::Success && (a[1] & kFlagKeyboard)) {
        const int keyboard_port = input::KeyboardPort();
        if (keyboard_port >= 0 && (any || user == uint32_t(keyboard_port))) {
            result = input::TakeKeystroke(k) ? input::KeyResult::Success : input::KeyResult::Empty;
            port = keyboard_port;
        } else if (keyboard_port >= 0 && !gamepad) result = input::KeyResult::Empty;
    }
    if (result != input::KeyResult::Success)
        return result == input::KeyResult::Empty ? kErrorEmpty : kErrorDeviceNotConnected;
    uint32_t out = a[2];
    W16(out, k.vk);
    W16(out + 2, k.unicode);
    W16(out + kKeystrokeFlags, k.flags);
    W8(out + kKeystrokeUser, uint8_t(port));
    W8(out + kKeystrokeHid, 0);
    W32(a[0], uint32_t(port));
    static std::atomic<uint32_t> logged{0};
    if (k.vk >= 0x5800 && k.vk <= 0x5837 && logged.fetch_add(1, std::memory_order_relaxed) < 32)
        LOGR("input: controller keystroke port=%d vk=%04X flags=%04X", port, unsigned(k.vk), unsigned(k.flags));
    return kErrorSuccess;
}

}  // namespace kernel
