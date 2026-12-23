#include "core/input.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <deque>
#include <mutex>

namespace input {
namespace {

// XInput.h: 5800..5807, 5810..5817, 5820..5827, 5830..5837.
constexpr uint16_t VirtualKey(unsigned key) { return uint16_t(0x5800 + (key / 8) * 0x10 + key % 8); }
constexpr uint32_t ButtonKeys(uint16_t buttons) {
    constexpr uint16_t masks[16] = {kA, kB, kX, kY, kRightShoulder, kLeftShoulder, 0, 0,
        kDpadUp, kDpadDown, kDpadLeft, kDpadRight, kStart, kBack, kLeftThumb, kRightThumb};
    uint32_t keys = 0;
    for (unsigned i = 0; i < 16; ++i)
        if (buttons & masks[i]) keys |= uint32_t(1) << i;
    return keys;
}

constexpr uint32_t StickKeys(int x, int y, int deadzone, unsigned first) {
    const int dx = (x > deadzone) - (x < -deadzone);
    const int dy = (y > deadzone) - (y < -deadzone);
    if (!dx && !dy) return 0;
    const unsigned key = dy > 0 ? (dx < 0 ? 4 : dx > 0 ? 5 : 0) :
                         dy < 0 ? (dx < 0 ? 7 : dx > 0 ? 6 : 1) : (dx > 0 ? 2 : 3);
    return uint32_t(1) << (first + key);
}

constexpr uint32_t PadKeys(const Pad& p) {
    return ButtonKeys(p.buttons) | (p.left_trigger > 30 ? 1u << 6 : 0) |
        (p.right_trigger > 30 ? 1u << 7 : 0) | StickKeys(p.lx, p.ly, 7849, 16) |
        StickKeys(p.rx, p.ry, 8689, 24);
}

constexpr size_t kQueueLimit = 64;  // enough to release and resynchronize all 32 virtual keys
constexpr uint64_t kRepeatDelay = 500, kRepeatInterval = 100;
struct PadKeyEvent {
    uint64_t order;
    unsigned key;
    uint16_t flags;
    bool keyboard;
};
struct PadKeyState {
    uint32_t physical = 0, keyboard = 0, held = 0, delivered = 0;
    std::array<uint64_t, 32> repeat{};
    std::deque<PadKeyEvent> events;
};
std::mutex g_pad_key_lock;
std::array<PadKeyState, 4> g_pad_keys;
uint64_t g_key_order = 0;

uint64_t Now() {
    return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

void RecoverOverflow(PadKeyState& state) {
    state.events.clear();
    // A dropped release must never leave a key held in the consumer.
    for (unsigned key = 0; key < 32; ++key)
        if (state.delivered & (1u << key)) state.events.push_back({++g_key_order, key, kKeyUp, false});
    for (unsigned key = 0; key < 32; ++key)
        if (state.held & (1u << key))
            state.events.push_back({++g_key_order, key, kKeyDown, (state.physical & (1u << key)) == 0});
}

bool Queue(PadKeyState& state, unsigned key, uint16_t flags, bool keyboard) {
    if (state.events.size() == kQueueLimit) {
        RecoverOverflow(state);
        return false;  // recovery represents the complete current state
    }
    state.events.push_back({++g_key_order, key, flags, keyboard});
    return true;
}

void SetKeys(PadKeyState& state, uint32_t physical, uint32_t keyboard, uint64_t now, bool keyboard_event) {
    const uint32_t old = state.held;
    state.physical = physical;
    state.keyboard = keyboard;
    state.held = physical | keyboard;
    const uint32_t changed = old ^ state.held;
    for (unsigned key = 0; key < 32; ++key)
        if (changed & (1u << key)) state.repeat[key] = (state.held & (1u << key)) ? now + kRepeatDelay : 0;
    for (unsigned key = 0; key < 32; ++key)
        if ((changed & (1u << key)) &&
            !Queue(state, key, (state.held & (1u << key)) ? kKeyDown : kKeyUp, keyboard_event)) return;
}

void Repeat(PadKeyState& state, uint64_t now) {
    for (unsigned key = 0; key < 32; ++key) {
        if (!(state.held & (1u << key)) || now < state.repeat[key]) continue;
        state.repeat[key] = now + kRepeatInterval;  // no catch-up burst after a loading stall
        if (!Queue(state, key, kKeyDown | kKeyRepeat, (state.physical & (1u << key)) == 0)) return;
    }
}

void ClearKeyboard(PadKeyState& state, uint64_t now) {
    std::erase_if(state.events, [](const PadKeyEvent& e) { return e.keyboard && !(e.flags & kKeyUp); });
    SetKeys(state, state.physical, 0, now, true);
    // A physical handoff may have left the union unchanged while its keyboard down was still queued.
    uint32_t queued = state.delivered;
    for (auto& event : state.events) {
        const uint32_t bit = 1u << event.key;
        if (event.flags & kKeyUp) queued &= ~bit;
        else {
            if (!(queued & bit)) event.flags = kKeyDown;
            queued |= bit;
        }
    }
    for (unsigned key = 0; key < 32; ++key)
        if ((state.held & ~queued & (1u << key)) && !Queue(state, key, kKeyDown, false)) return;
}

bool TakeQueued(int& port, Keystroke& out) {
    int selected = port;
    if (selected < 0) {
        for (int i = 0; i < 4; ++i)
            if (!g_pad_keys[i].events.empty() && (selected < 0 ||
                g_pad_keys[i].events.front().order < g_pad_keys[selected].events.front().order)) selected = i;
    }
    if (selected < 0 || selected >= 4 || g_pad_keys[selected].events.empty()) return false;
    auto& state = g_pad_keys[selected];
    const auto event = state.events.front();
    state.events.pop_front();
    if (event.flags & kKeyUp) state.delivered &= ~(1u << event.key);
    else state.delivered |= 1u << event.key;
    out = {VirtualKey(event.key), 0, event.flags};
    port = selected;
    return true;
}

}  // namespace

void NotePhysicalPad(int port, const Pad& pad) {
    if (port < 0 || port >= 4) return;
    std::lock_guard lock(g_pad_key_lock);
    auto& state = g_pad_keys[port];
    SetKeys(state, pad.connected ? PadKeys(pad) : 0, state.keyboard, Now(), false);
}

void NoteKeyboardPadButtons(int port, uint16_t buttons) {
    std::lock_guard lock(g_pad_key_lock);
    if (Captured()) {
        g_pad_keys = {};
        return;
    }
    const auto now = Now();
    for (int i = 0; i < 4; ++i) {
        auto& state = g_pad_keys[i];
        if (i == port) SetKeys(state, state.physical, ButtonKeys(buttons), now, true);
        else ClearKeyboard(state, now);
    }
}

void ClearKeyboardPad() { NoteKeyboardPadButtons(-1, 0); }

KeyResult TakePadKeystroke(int& port, Keystroke& out) {
    if (port < -1 || port >= 4) return KeyResult::Disconnected;
    bool connected = false;
    for (int i = 0; i < 4; ++i)
        if (port < 0 || port == i) connected |= Poll(i, false).connected;
    std::lock_guard lock(g_pad_key_lock);
    if (Captured()) {
        g_pad_keys = {};
        return connected ? KeyResult::Empty : KeyResult::Disconnected;
    }
    const auto now = Now();
    for (int i = 0; i < 4; ++i)
        if (port < 0 || port == i) Repeat(g_pad_keys[i], now);
    if (TakeQueued(port, out)) return KeyResult::Success;
    return connected ? KeyResult::Empty : KeyResult::Disconnected;
}

}  // namespace input
