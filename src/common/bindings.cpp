#include "bindings.h"
#include "app/app.h"
#include "core/input.h"
#include <algorithm>
#include <toml++/toml.hpp>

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

namespace hellboy::bindings {
namespace {
// The low 16 bits are the controller's button mask. Alternate keys simply
// activate the same bit, including for the right trigger.
enum : uint32_t {
    Forward = 1u << 16, Backward = 1u << 17, Left = 1u << 18, Right = 1u << 19,
    LookUp = 1u << 20, LookDown = 1u << 21, LookLeft = 1u << 22, LookRight = 1u << 23,
    LT = 1u << 24, RT = 1u << 25,
};

struct Action {
    const char* label;
    const char* key;
    int initial;
    uint32_t mask;
};
constexpr Action actions[] = {
    {"Move Forward", "forward", 'W', Forward}, {"Move Back", "backward", 'S', Backward},
    {"Move Left", "left", 'A', Left}, {"Move Right", "right", 'D', Right},
    {"Look Up", "look_up", 'I', LookUp}, {"Look Down", "look_down", 'K', LookDown},
    {"Look Left", "look_left", 'J', LookLeft}, {"Look Right", "look_right", 'L', LookRight},
    {"Attack (X)", "x", 'Q', input::kX}, {"Heavy Attack (Y)", "y", 'F', input::kY},
    {"Action (A)", "a", VK_SPACE, input::kA}, {"Finisher (B)", "b", VK_MBUTTON, input::kB},
    {"Shoot (LT)", "left_trigger", VK_SHIFT, LT}, {"Grab (RT)", "right_trigger", 'E', RT},
    {"Left Bumper", "left_shoulder", 'R', input::kLeftShoulder},
    {"Right Bumper", "right_shoulder", 'G', input::kRightShoulder},
    {"Left Stick Click", "left_click", 'Z', input::kLeftThumb},
    {"Right Stick Click", "right_click", 'C', input::kRightThumb},
    {"D-pad Up", "dpad_up", VK_UP, input::kDpadUp}, {"D-pad Down", "dpad_down", VK_DOWN, input::kDpadDown},
    {"D-pad Left", "dpad_left", VK_LEFT, input::kDpadLeft}, {"D-pad Right", "dpad_right", VK_RIGHT, input::kDpadRight},
    {"Start", "start", VK_RETURN, input::kStart}, {"Back", "back", 'T', input::kBack},
    {"Attack / Fire", "x_alt", VK_LBUTTON, input::kX},
    {"Heavy (Alt)", "y_alt", 0, input::kY},
    {"Grab (Alt)", "right_trigger_alt", VK_CONTROL, RT},
    {"Aim (Hold)", "aim", VK_RBUTTON, 0},  // Positional targeting, handled by input.cpp.
};
static_assert(std::size(actions) == kRows);

using Map = std::array<int, kRows>;
constexpr Map defaults = [] {
    Map value{};
    for (int i = 0; i < kRows; ++i) value[i] = actions[i].initial;
    return value;
}();
struct Controls {
    Map keys = defaults;
    int sensitivity = 100;
    bool autoAim = false;
    bool operator==(const Controls&) const = default;
};
Controls active, draft;
bool opened = false;
std::string status;

bool Valid(int64_t key) {
    if (!key || key == VK_LBUTTON || key == VK_RBUTTON || (key >= VK_MBUTTON && key <= VK_XBUTTON2)) return true;
    if (key == VK_ESCAPE || key == VK_DELETE || key == VK_F3 || key == VK_F10 || key == VK_MENU ||
        key == VK_LWIN || key == VK_RWIN || (key >= VK_LSHIFT && key <= VK_RMENU)) return false;
#ifdef _WIN32
    return key >= VK_BACK && key <= 254 && MapVirtualKeyW(UINT(key), MAPVK_VK_TO_VSC);
#else
    return key >= VK_BACK && key <= 254 && app::SdlKey(key) != SDLK_UNKNOWN;
#endif
}

int Assign(Map& map, int row, int key) {
    for (int i = 0; key && i < kRows; ++i) {
        if (i != row && map[i] == key) {
            std::swap(map[row], map[i]);
            return i;
        }
    }
    map[row] = key;
    return -1;
}

std::string KeyName(int vk) {
    switch (vk) {
    case 0: return "Unbound";
    case VK_LBUTTON: return "Left Mouse";
    case VK_RBUTTON: return "Right Mouse";
    case VK_MBUTTON: return "Middle Mouse";
    case VK_XBUTTON1: return "Mouse 4";
    case VK_XBUTTON2: return "Mouse 5";
    case VK_SHIFT: return "Shift";
    case VK_CONTROL: return "Ctrl";
    }
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) return std::string(1, char(vk));
#ifdef _WIN32
    LONG scan = LONG(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC) << 16);
    if ((vk >= VK_PRIOR && vk <= VK_DOWN) || vk == VK_INSERT || vk == VK_DIVIDE) scan |= 1 << 24;
    wchar_t name[64]{};
    char text[192]{};
    if (GetKeyNameTextW(scan, name, int(std::size(name))) &&
        WideCharToMultiByte(CP_UTF8, 0, name, -1, text, int(sizeof(text)), nullptr, nullptr)) return text;
#else
    if (auto* name = SDL_GetKeyName(app::SdlKey(vk)); name && *name) return name;
#endif
    return "Key " + std::to_string(vk);
}
}  // namespace

std::array<int, kRows> Snapshot() {
    std::lock_guard lock(app::UiLock());
    return active.keys;
}

float AimScale() {
    std::lock_guard lock(app::UiLock());
    return active.sensitivity / 100.f;
}

bool AutoAim() {
    std::lock_guard lock(app::UiLock());
    return active.autoAim;
}

void Merge(input::Pad& pad, const std::array<bool, 256>& keys) {
    std::lock_guard lock(app::UiLock());
    uint32_t down = 0;
    for (int i = 0; i < kRows; ++i)
        if (active.keys[i] && keys[active.keys[i]]) down |= actions[i].mask;
    pad.buttons |= uint16_t(down);
    if (down & LT) pad.left_trigger = 255;
    if (down & RT) pad.right_trigger = 255;
    auto axis = [&](int16_t& value, uint32_t negative, uint32_t positive) {
        if (bool(down & negative) != bool(down & positive)) value = (down & positive) ? 32767 : -32767;
    };
    axis(pad.lx, Left, Right);
    axis(pad.ly, Backward, Forward);
    axis(pad.rx, LookLeft, LookRight);
    axis(pad.ry, LookDown, LookUp);
}

void Load(const void* table) {
    std::lock_guard lock(app::UiLock());
    const auto controls = (*static_cast<const toml::table*>(table))["controls"];
    Map value = defaults;
    // Migrate the old right-click default. Keep custom assignments and explicit unbinds.
    const auto oldPower = controls["y_alt"].value_exact<int64_t>();
    const bool legacy = !controls["aim"] && oldPower && Valid(*oldPower);
    if (legacy && *oldPower != VK_RBUTTON) value[kAim] = 0;
    // Only upgrade the complete old combat layout. A player can still rebind
    // to that exact layout and keep it on the next launch.
    const bool oldCombat = !controls["layout_version"] && controls["y"] == int('E') &&
                           controls["b"] == int('F') && controls["right_trigger"] == VK_CONTROL &&
                           (!controls["right_trigger_alt"] || controls["right_trigger_alt"] == VK_MBUTTON);
    std::array<bool, 256> assigned{};
    for (int i = 0; i < kRows; ++i) {
        const std::string_view name = actions[i].key;
        if (oldCombat && (name == "y" || name == "b" || name == "right_trigger" || name == "right_trigger_alt")) continue;
        auto key = controls[actions[i].key].value_exact<int64_t>();
        if (legacy && name == "y_alt" && key == VK_RBUTTON) continue;
        if (!key || !Valid(*key) || (*key && assigned[*key])) continue;
        Assign(value, i, int(*key));
        assigned[*key] = true;
    }
    Controls loaded{value};
    auto speed = controls["mouse_sensitivity"].value_exact<int64_t>();
    if (speed && *speed >= kMinSensitivity && *speed <= kMaxSensitivity && *speed % kSensitivityStep == 0)
        loaded.sensitivity = int(*speed);
    loaded.autoAim = controls["mouse_auto_aim"].value_exact<bool>().value_or(loaded.autoAim);
    active = draft = loaded;
}

void Save(void* table) {
    std::lock_guard lock(app::UiLock());
    toml::table controls;
    controls.insert("layout_version", 2);
    for (int i = 0; i < kRows; ++i) controls.insert(actions[i].key, active.keys[i]);
    controls.insert("mouse_sensitivity", active.sensitivity);
    controls.insert("mouse_auto_aim", active.autoAim);
    static_cast<toml::table*>(table)->insert_or_assign("controls", std::move(controls));
}

void Open() {
    std::lock_guard lock(app::UiLock());
    draft = active;
    status.clear();
    opened = true;
}

void Close() {
    std::lock_guard lock(app::UiLock());
    draft = active;
    status.clear();
    opened = false;
}

void Defaults() {
    std::lock_guard lock(app::UiLock());
    if (!opened) return;
    draft = {};
    status.clear();
}

int DraftSensitivity() {
    std::lock_guard lock(app::UiLock());
    return draft.sensitivity;
}

void SetSensitivity(int percent) {
    std::lock_guard lock(app::UiLock());
    if (!opened) return;
    percent = std::clamp(percent, kMinSensitivity, kMaxSensitivity);
    draft.sensitivity = (percent + kSensitivityStep / 2) / kSensitivityStep * kSensitivityStep;
    status.clear();
}

bool DraftAutoAim() {
    std::lock_guard lock(app::UiLock());
    return draft.autoAim;
}

void ToggleAutoAim() {
    std::lock_guard lock(app::UiLock());
    if (!opened) return;
    draft.autoAim = !draft.autoAim;
    status.clear();
}

bool Bind(int row, int vk) {
    std::lock_guard lock(app::UiLock());
    if (!opened || row < 0 || row >= kRows) return false;
    if (!Valid(vk)) {
        status = "Key unavailable.";
        return false;
    }
    int other = Assign(draft.keys, row, vk);
    status = other >= 0 ? std::string("Swapped with ") + Label(other) : "";
    return true;
}

bool Dirty() {
    std::lock_guard lock(app::UiLock());
    return draft != active;
}

bool Apply() {
    std::lock_guard lock(app::UiLock());
    if (!opened) return false;
    if (draft == active) return true;
    auto old = std::exchange(active, draft);
    if (!app::Save()) {
        active = old;
        status = "Save failed. Retry Apply.";
        return false;
    }
    status = "Controls saved.";
    return true;
}

const char* Label(int row) {
    return row >= 0 && row < kRows ? actions[row].label : "";
}

std::string Value(int row) {
    std::lock_guard lock(app::UiLock());
    return row >= 0 && row < kRows ? KeyName(draft.keys[row]) : "";
}

std::string Status() {
    std::lock_guard lock(app::UiLock());
    if (status.empty() && draft != active) return "Apply to save.";
    return status;
}
}  // namespace hellboy::bindings
