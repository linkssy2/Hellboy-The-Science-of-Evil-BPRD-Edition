#include "bindings.h"
#include "graphics_options.h"
#include "input.h"
#include "fps.h"
#include "prompts.h"
#include "app/app.h"
#include "audio/xaudio2.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#ifdef _WIN32
#include <windows.h>
#else
#include "app/host_window.h"
#endif
#include "menu_slider.h"
#include "menu_chapters.h"
#include "core/input.h"

#include <array>
#include <cmath>
#include <vector>

PPC_EXTERN_FUNC(__imp__sub_8244B210);
PPC_EXTERN_FUNC(__imp__sub_823B4840);
PPC_EXTERN_FUNC(__imp__sub_823B8780);

namespace hellboy::ui {
namespace {
enum Action : uint16_t {
    None = 0, Up = input::kDpadUp, Down = input::kDpadDown, Left = input::kDpadLeft,
    Right = input::kDpadRight, Confirm = input::kA, Cancel = input::kB, Refresh = input::kX,
    Start = input::kStart
};
struct Target {
    float x, y, width, height;
    uint32_t screen, button;
    Action action;
    bool Contains(float px, float py) const {
        return px >= x && px < x + width && py >= y && py < y + height;
    }
};

// Guest UI thread only. Use the previous draw's transforms for hit testing.
std::vector<Target> targets;
uint32_t active, dragging;
bool pcPrompts;

struct Speaker { uint32_t id; const char* label; };
constexpr Speaker layouts[] = {
    {audio::kOutputAuto, "Auto"}, {audio::kOutputMono, "Mono"}, {audio::kOutputStereo, "Stereo"},
    {audio::kOutputSurround, "5.1"}, {audio::kOutputSurround71, "7.1"}
};
bool speakerError;

int SpeakerIndex() {
    for (int i = 0; i < std::size(layouts); ++i)
        if (app::Get().audio_output == layouts[i].id) return i;
    return 0;
}

void CycleSpeaker(int direction) {
    std::lock_guard lock(app::UiLock());
    auto& output = app::Get().audio_output;
    const auto old = output;
    constexpr int count = int(std::size(layouts));
    output = layouts[(SpeakerIndex() + direction + count) % count].id;
    speakerError = !app::Save();
    if (speakerError) output = old;
    else audio::SetOutputMode(output);
}

constexpr int pageRows = 9, pages = 3;
constexpr float trackWidth = 320;
constexpr int sensitivityRange = bindings::kMaxSensitivity - bindings::kMinSensitivity;
struct Editor {
    uint32_t owner = 0;
    bool keys = false, capture = false, pause = false, invalidKey = false;
    int page = 0, row = 0;
    bool quit = false, sliding = false;
    float Center() const { return pause ? 640 : 874; }
    float Top() const { return pause ? 151 : 128; }
    bool HasSlider() const { return keys && page == 0; }
    bool IsAutoAim(int index) const { return HasSlider() && index == 1; }
    int FirstBinding() const { return HasSlider() ? 2 : 0; }
    float Step() const {
        if (HasSlider()) return pause ? 26 : 30;
        if (keys && page == pages - 1) return pause ? 30 : 35;
        return pause ? 32 : 38;
    }
    int Rows() const {
        if (keys) return page == pages - 1 ? bindings::kRows - page * pageRows : pageRows + FirstBinding();
        return page ? graphics::kRows - graphics::kBasicRows : graphics::kBasicRows + 1;
    }
    int Graphic(int index) const { return (page ? graphics::kBasicRows : 0) + index; }
    void SwitchGraphics() {
        page ^= 1;
        row = page ? 0 : graphics::kBasicRows;
    }
    int Binding(int index) const { return page * pageRows + index - FirstBinding(); }
    Mode InputMode() const { return capture ? Mode::Capture : Mode::Edit; }
    void Close() {
        if (keys) bindings::Close();
        else if (!quit) graphics::Close();
        *this = {};
    }

    void Update(const MenuInput& in) {
        using namespace input;
        if (quit) {
            const auto x = in.click ? in.clickX : in.x;
            const auto y = in.click ? in.clickY : in.y;
            const int hit = int(std::floor((y - 310) / 50));
            const bool inside = std::abs(x - Center()) <= 200 && (hit == 0 || hit == 1);
            if (in.back || (in.buttons & kB)) return Close();
            if (inside && (in.moved || in.click)) row = hit;
            if (in.wheel || (in.buttons & (kDpadUp | kDpadDown))) row ^= 1;
            if ((in.buttons & kA) || (inside && in.click)) {
                if (row == 1) {
#ifdef _WIN32
                    if (auto hwnd = static_cast<HWND>(app::Window())) PostMessageW(hwnd, WM_CLOSE, 0, 0);
#else
                    app::PostHostMessage(static_cast<app::HostWindow>(app::Window()), WM_CLOSE, 0, 0);
#endif
                }
                Close();
            }
            return;
        }
        if (!keys) graphics::Update();
        if (capture) {
            if (in.key == 27 || (in.buttons & kB)) capture = false;
            else if (in.key) capture = invalidKey = !bindings::Bind(Binding(row), in.key == 46 ? 0 : in.key);
            return;
        }
        const bool preview = !keys && graphics::Previewing();
        const int apply = Rows() + 1;
        const float x = (in.click ? in.clickX : in.x) - Center();
        const float y = (in.click ? in.clickY : in.y) - Top();
        // The sensitivity label and track occupy two lines but one selectable row.
        int hit = int(std::floor(y / Step()));
        if (HasSlider() && hit > 0) --hit;
        const bool inside = std::abs(x) <= 220;
        const bool click = in.click && inside;
        if (in.back || (in.buttons & kB) || (click && hit == apply + 2)) {
            if (preview) graphics::Revert();
            else if (!keys && page) SwitchGraphics();
            else Close();
            return;
        }
        if (preview) {
            row = apply;
            if ((in.buttons & kA) || (click && hit == apply)) graphics::Apply();
            return;
        }
        if (in.click) sliding = false;
        if (HasSlider() && (sliding || (click && hit == 0 && y >= Step() && std::abs(x) <= trackWidth / 2 + 10))) {
            row = 0;
            sliding = in.held;
            if (in.click || in.held || in.moved) {
                const float amount = std::clamp(.5f + x / trackWidth, 0.f, 1.f);
                bindings::SetSensitivity(bindings::kMinSensitivity + int(std::lround(amount * sensitivityRange)));
            }
            return;
        }
        if (inside && (in.moved || click) && hit >= 0 && hit <= apply) row = hit;
        if (HasSlider() && inside && hit == 0 && in.wheel) {
            row = 0;
            bindings::SetSensitivity(bindings::DraftSensitivity() + in.wheel * bindings::kSensitivityStep);
            return;
        }
        const int step = !!(in.buttons & kDpadDown) - !!(in.buttons & kDpadUp) - in.wheel;
        row = (row + step % (apply + 1) + apply + 1) % (apply + 1);
        const bool accept = (in.buttons & kA) || (click && hit == row);
        int dir = !!(in.buttons & kDpadRight) - !!(in.buttons & kDpadLeft);
        if (keys) {
            if (HasSlider() && row == 0 && dir) {
                bindings::SetSensitivity(bindings::DraftSensitivity() + dir * bindings::kSensitivityStep);
                return;
            }
            if (IsAutoAim(row) && (dir || accept)) {
                bindings::ToggleAutoAim();
                return;
            }
            if (in.buttons & kLeftShoulder) dir = -1;
            if (in.buttons & kRightShoulder) dir = 1;
            if (click && hit == -1) dir = x < 0 ? -1 : 1;
            if (dir) {
                const int oldRows = Rows();
                page = (page + pages + dir) % pages;
                row = row >= oldRows ? Rows() + row - oldRows : std::min(row, Rows() - 1);
                return;
            }
            if (HasSlider() && row == 0) return;
        } else if ((in.buttons & (kLeftShoulder | kRightShoulder)) ||
                   (!page && row == graphics::kBasicRows && (dir || accept))) {
            return SwitchGraphics();
        } else if (row < Rows() && (dir || accept)) {
            graphics::Cycle(Graphic(row), dir ? dir : click && x < -150 ? -1 : 1);
        }
        if (!accept) return;
        if (row == apply) {
            if (keys) bindings::Apply();
            else graphics::Apply();
        } else if (row == Rows()) {
            if (keys) bindings::Defaults();
            else graphics::Defaults();
        } else if (keys) {
            capture = true;
            invalidKey = false;
        }
    }
} editor;

// Reuse the original typeface, material, colour and transform. Keep all temporary
// big-endian arguments in a separate guest stack frame for the synchronous call.
struct TextDraw {
    PPCContext& ctx;
    uint8_t* base;
    uint32_t matrix;

    // Keep the localized sentence, mixed case and native multiline layout.
    // Several of the disc's PC strings still refer to a console.
    bool AutosaveFooter() const {
        const auto original = Text(uint32_t(ctx.r[4]));
        if (original.size() > 240) return false;
        static constexpr std::pair<std::string_view, std::string_view> phrases[] = {
            {"Xbox 360 console while", "PC\nwhile"},
            {"deine Xbox 360 Konsole", "deinen PC"},
            {"la consola Xbox 360", "el PC"},
            {"spegnere la console Xbox 360", "spegnere il PC"},
            {"la console Xbox 360", "le PC"}
        };
        for (auto [console, pc] : phrases) {
            const auto pos = original.find(console);
            if (pos == std::string_view::npos) continue;
            std::string text(original);
            text.replace(pos, console.size(), pc);
            auto call = ctx;
            const auto sp = uint32_t(ctx.r[1]) - 384;
            PPC_ST32(sp + 84, matrix);
            std::memcpy(base + sp + 128, text.c_str(), text.size() + 1);
            call.r[1] = sp;
            call.r[4] = sp + 128;
            __imp__sub_8244B210(call, base);
            return true;
        }
        return false;
    }

    void Line(std::string text, float x, float y, float width, float size, int align = 1,
              const uint8_t* ink = nullptr) const {
        if (text.empty() || text.size() > 240) return;
        auto call = ctx;
        const auto sp = uint32_t(call.r[1]) - 512;
        const auto transform = sp + 128, dims = sp + 192, str = sp + 224;
        std::memcpy(base + transform, base + matrix, 64);
        std::memcpy(base + dims, base + uint32_t(ctx.r[6]), 16);
        PPC_STF32(transform + 48, x);
        PPC_STF32(transform + 52, -y);
        PPC_STF32(dims, width);
        PPC_STF32(dims + 4, size + 2);
        PPC_ST32(sp + 84, transform);
        for (auto& ch : text) if (ch >= 'a' && ch <= 'z') ch -= 'a' - 'A';
        std::memcpy(base + str, text.c_str(), text.size() + 1);
        call.r[1] = sp;
        call.r[4] = str;
        call.r[6] = call.r[8] = dims;
        call.r[7] = align;
        if (ink) {
            std::memcpy(base + sp + 208, ink, 16);
            call.r[9] = sp + 208;
        }
        call.f[1] = size;
        __imp__sub_8244B210(call, base);
    }

    void Sensitivity(float cx, float y, float size, bool focus) const {
        const int percent = bindings::DraftSensitivity();
        if (focus) Line(">", cx - 220, y, 24, size);
        Line("Mouse Sensitivity", cx - 190, y, 300, size, 0);
        Line(std::to_string(percent) + "%", cx + 110, y, 83, size, 2);

        // Draw UI_Slider with the game's track and thumb, on a temporary guest
        // frame so the Controls screen's controller sensitivity stays untouched.
        auto call = ctx;
        const auto sp = uint32_t(ctx.r[1]) - 384;
        const auto slider = sp + 96, transform = slider + 192;
        std::memset(base + slider, 0, 192);
        std::memcpy(base + transform, base + matrix, 64);
        for (int i = 0; i < 16; i += 4) {
            PPC_STF32(transform + 64 + i, 1.f);
            PPC_STF32(slider + 80 + i, 1.f);
        }
        PPC_STF32(transform + 48, cx - trackWidth / 2);
        PPC_STF32(transform + 52, -(y + editor.Step() + 5));
        // Keep the track legible on the pause sheet. The arrow marks focus.
        PPC_ST32(slider + 36, 0x4000);
        PPC_STF32(slider + 96, 16.f);
        PPC_STF32(slider + 100, trackWidth);
        PPC_STF32(slider + 104, 1.f);
        PPC_STF32(slider + 176, float(percent - bindings::kMinSensitivity) / sensitivityRange);
        PPC_STF32(slider + 184, 1.f);
        call.r[1] = sp;
        kernel::CallGuest(call, 0x823BB310, {slider, transform});
    }

    void Page() const {
        const auto& e = editor;
        const float cx = e.Center(), h = e.Step(), size = h - 5;
        const bool preview = !e.keys && graphics::Previewing();
        auto y = [&](int i) { return e.Top() + h * (i + (e.HasSlider() && i > 0)); };
        if (e.keys) Line("<  PAGE " + std::to_string(e.page + 1) + " / 3  >", cx - 210, y(-1), 420, size);
        for (int i = 0; i <= e.Rows() + 1; ++i) {
            const bool focus = i == e.row;
            if (e.HasSlider() && i == 0) {
                Sensitivity(cx, y(i), size, focus);
            } else if (e.IsAutoAim(i)) {
                Line("Auto Aim", cx - 190, y(i), 213, size, 0);
                Line(bindings::DraftAutoAim() ? "On" : "Off", cx + 27, y(i), 166, size, 2);
                if (focus) {
                    Line("<", cx - 220, y(i), 24, size);
                    Line(">", cx + 196, y(i), 24, size);
                }
            } else if (!e.keys && !e.page && i == graphics::kBasicRows) {
                Line(focus ? "[ Advanced > ]" : "Advanced >", cx - 214, y(i), 428, size);
            } else if (i < e.Rows()) {
                int key = e.Binding(i);
                std::string label = e.keys ? bindings::Label(key) : graphics::Label(e.Graphic(i));
                std::string value = e.keys ? bindings::Value(key) : graphics::Value(e.Graphic(i));
                if (e.capture && focus) value = "Press key...";
                if (focus) Line(e.keys ? ">" : "<", cx - 220, y(i), 24, size);
                Line(label, cx - 190, y(i), 213, size, 0);
                Line(value, cx + 27, y(i), 166, size, 2);
                if (focus && !e.keys) Line(">", cx + 196, y(i), 24, size);
            } else {
                std::string name = i == e.Rows() ? "Defaults" : preview ? "Keep changes" : "Apply";
                Line(focus ? "[ " + name + " ]" : name, cx - 214, y(i), 428, size);
            }
        }
        auto status = e.keys ? bindings::Status() : graphics::Status();
        if (e.capture && !e.invalidKey) status = "Del clears   Esc cancels";
        if (status.empty()) {
            if (e.HasSlider() && e.row == 0) status = pcPrompts ? "Drag or use Left / Right" : "Left / Right to adjust";
            else if (e.IsAutoAim(e.row)) status = "Off keeps targets marked for manual aim";
            else if (e.keys) status = pcPrompts ? "Enter to bind   Left / Right to page" : "A to bind   LB / RB to page";
            else if (e.row >= e.Rows()) status = e.row == e.Rows() ? "Reset both graphics pages" : "Save both graphics pages";
            else if (!e.page && e.row == graphics::kBasicRows) status = "View, MSAA and textures";
            else status = graphics::Hint(e.Graphic(e.row));
        }
        Line(status, cx - 215, y(e.Rows() + 2), 430, size - 2);
        if (!e.capture) Line(std::string(pcPrompts ? "Esc" : "B") + (preview ? "  Revert" : "  Back"),
                             cx - 215, y(e.Rows() + 3), 430, size - 2);
    }
};

struct Hint { std::string_view key; const char* text; Action action; };
constexpr Hint hints[] = {
    {"TEXT_UI_SELECTBUTTON", "Enter  Select", Confirm}, {"TEXT_UI_BACKBUTTON", "Esc  Back", Cancel},
    {"TEXT_UI_NEXTABUTTON", "Enter  Next", Confirm}, {"TEXT_UI_READYBUTTON", "Enter  Ready", Confirm},
    {"TEXT_UI_PRESSSTART", "Press Enter", Start}, {"TEXT_UI_REFRESHBUTTON", "Q  Refresh", Refresh},
    {"TEXT_UI_NEXTSELECTION", "Up / Down", Down}, {"TEXT_UI_NEXTCHAPTER", "PgUp / PgDn", Right}
};

// The pause move list uses the same localization IDs in all languages.
// Preserve the game's order, optional strikes, simultaneous presses and holds.
std::string Combo(std::string_view key) {
    static constexpr std::pair<std::string_view, const char*> moves[] = {
        {"THREESQUARE", "XXX"}, {"FOURSQUARE", "XXXX"}, {"FIVESQUARE", "XXXXX"},
        {"TRIANGLE", "Y"}, {"HOLDTRIANGLE", "H"}, {"HOLDTRIANGLETRIANGLE", "HY"},
        {"DOUBLESQUARETRIANGLE", "(X)XY"}, {"DOUBLESQUAREHOLDTRIANGLE", "(X)XH"},
        {"HOLDTRIANGLESQUARESQUARE", "YXX"}, {"SQUARETRIANGLESQUARE", "XYX"},
        {"SQUARESQUARETRIANGLE", "XXY"}, {"FOURSQUARETRIANGLE", "XXXXY"},
        {"CROSSPLUSSQUARE", "A+X"}, {"TRIANGLECIRCLE", "Y+B"},
        {"CROSSTRIANGLE", "AY"}, {"CROSSSQUARE", "AX"}, {"SQUARETRIANGLE", "XY"},
        {"TRIANGLESQUARE", "YX"}, {"LEFTPLUSSQUARE", "L+X"}
    };
    if (!key.starts_with("TEXT_UI_")) return {};
    for (auto [id, sequence] : moves) {
        if (id != key.substr(8)) continue;
        std::string text;
        for (char c : std::string_view(sequence)) {
            if (!text.empty() && c != ')' && text.back() != '(') text += " ";
            switch (c) {
            case 'X': text += bindings::Value(8); break;
            case 'H': text += "Hold "; [[fallthrough]];
            case 'Y': text += bindings::Value(9); break;
            case 'A': text += bindings::Value(10); break;
            case 'B': text += bindings::Value(11); break;
            case 'L': text += bindings::Value(12); break;
            default: text += c; break;
            }
        }
        return text;
    }
    return {};
}

bool Draw(PPCContext& ctx, uint8_t* base) {
    const uint32_t widget = uint32_t(ctx.r[31]), owner = Screen(widget);
    const uint32_t parent = detail::Field(widget, 20);
    const auto key = Text(detail::Field(widget, 196));
    const auto matrix = PPC_LD32(ctx.r[1] + 84);
    const float x = PPC_LDF32(matrix + 48), y = -PPC_LDF32(matrix + 52);
    const float w = PPC_LDF32(ctx.r[6]), size = float(ctx.f[1]);
    const int align = int(ctx.r[7]);
    const TextDraw draw{ctx, base, matrix};
    if (key == "TEXT_UI_AUTOSAVEFOOTER") return draw.AutosaveFooter();
    if (pcPrompts && Name(owner).starts_with("UIScreenCombos")) {
        // The original button glyphs are white. Borrow the move name's ink
        // so ordinary key names remain readable against the light paper.
        static std::array<uint8_t, 16> ink;
        static uint32_t inkOwner;
        if (key.starts_with("TEXT_MOVES_")) {
            std::memcpy(ink.data(), base + uint32_t(ctx.r[9]), ink.size());
            inkOwner = owner;
        }
        auto combo = Combo(key);
        if (!combo.empty()) {
            draw.Line(combo, x, y, w, size, align, owner == inkOwner ? ink.data() : nullptr);
            return true;
        }
    }
    if (editor.owner && editor.owner == owner) {
        if (editor.quit) {
            if (Name(parent) == "UIButtonPcQuit") {
                const float left = editor.Center() - 200;
                draw.Line("Quit to desktop?", left, 235, 400, 42);
                draw.Line(editor.row == 0 ? "[ Cancel ]" : "Cancel", left, 310, 400, 38);
                draw.Line(editor.row == 1 ? "[ Quit ]" : "Quit", left, 360, 400, 38);
            }
        } else if (key == "TEXT_UI_OPTIONS") {
            editor.pause = x + w * .5f < 750 && w > 400;
            draw.Line(editor.keys ? "Mouse & Keyboard" : editor.page ? "Advanced" : "Graphics",
                      x, editor.pause ? 79.f : y, w, size, align);
        } else if (Name(parent) == (editor.keys ? "UIButtonPcBindings" : "UIButtonPcGraphics")) {
            editor.pause = x + w * .5f < 750;
            draw.Page();
        }
        return true;
    }
    if (active && owner == active && detail::Type(parent) == 7) {
        const auto extra = Find(parent, "UI_Checkbox") ? 60.f : 0.f;
        const bool slider = Find(parent, "UI_Slider") != 0;
        targets.push_back({x - 6, y - 2, w + extra + 12, slider ? 40.f : size + 4, owner, parent, Confirm});
        if (Name(parent) == "UIButtonPcSpeakers") {
            std::lock_guard lock(app::UiLock());
            const auto label = std::string("Speakers  < ") + layouts[SpeakerIndex()].label + " >";
            draw.Line(label, x, y, w, size, align);
            if (speakerError) draw.Line("Could not save settings", x, y + size, w, 28, align);
            return true;
        }
        if (slider)
            targets.push_back({x + .5f * w - 172, y + 39, 344, 22, owner, parent, None});
    }
    for (auto& hint : hints) {
        if (key != hint.key) continue;
        if (editor.owner) return true;
        if (active && Name(active) != "UIScreenDialog1")
            targets.push_back({x - 3, y - 4, w + 6, size + 8, active, 0, hint.action});
        if (pcPrompts) draw.Line(hint.text, x, y, w, size, align);
        return pcPrompts;
    }
    return false;
}

void Pointer(PPCContext& ctx, const MenuInput& in) {
    auto name = Name(active);
    if (!in.held) dragging = 0;
    if (in.back) return PressMenuButton(name == "UIScreenHudMainMenu" ? Start : Cancel);
    if (in.wheel) return PressMenuButton(in.wheel > 0 ? Up : Down);
    if (!in.click && !in.moved) return;
    const float x = in.click ? in.clickX : in.x, y = in.click ? in.clickY : in.y;
    if (dragging && !in.click) {
        Drag(ctx, dragging, x);
        return;
    }
    if (x < 0 || x >= 1280 || y < 0 || y >= 720) return;
    if (name == "UIScreenStart") {
        if (in.click) PressMenuButton(Start);
        return;
    }
    if (Chapter(ctx, active, x, y, in.click)) return;
    for (const auto& t : targets) {
        if (t.screen != active || !t.Contains(x, y)) continue;
        if (t.button && !Select(ctx, detail::Field(t.button, 20), t.button)) continue;
        if (!in.click) return;
        if (t.button && Name(t.button) == "UIButtonPcSpeakers") {
            // The chevrons surround the value in the right half of the row.
            CycleSpeaker(x < t.x + t.width * .72f ? -1 : 1);
        } else if (t.action == None) {
            if (Drag(ctx, t.button, x)) dragging = t.button;
        } else if (t.action == Right || t.action == Down) {
            const bool first = x < t.x + t.width * .5f;
            PressMenuButton(t.action == Right ? (first ? Left : Right) : (first ? Up : Down));
        } else PressMenuButton(t.action);
        return;
    }
    if (in.click && (name.starts_with("UIScreenCombos") || name == "UIScreenBonusArt" ||
                     name == "UIScreenCredits" || name.starts_with("UIScreenVideo"))) PressMenuButton(Confirm);
}

void Tick(PPCContext& ctx, uint8_t* base, uint32_t owner) {
    if (active != owner) {
        dragging = 0;
        speakerError = false;
        if (editor.owner) editor.Close();
        active = owner;
    }
    const auto name = Name(active);
    const Mode mode = editor.owner ? editor.InputMode() : !active ? Mode::Play :
                      name == "UIScreenStart" ? Mode::Title :
                      name == "UIScreenHudMainMenu" ? Mode::Pause : Mode::Menu;
    auto in = ReadMenuInput(mode, active);
    const bool ready = active && PPC_LD8(0x82D9D99C) && PPC_LDF32(0x82D9D9A0) <= 0;
    if (UpdateIntro(name, ready, detail::Field(0x82D9D7E8, 216) != 0, PPC_LDF32(0x82D9DF14), PPC_LD32(0x82D67BAC)))
        LOGR("launcher: Skip intro requested Start on %.*s", int(name.size()), name.data());
    pcPrompts = PcPrompts();
    SetMenuCursor(name);
    if (editor.owner) {
        editor.Update(in);
        const Mode next = editor.owner ? editor.InputMode() : Mode::Menu;
        if (next != mode) ReadMenuInput(next, active);
    } else if (ready) {
        Pointer(ctx, in);
    }
    targets.clear();
}
}  // namespace
}  // namespace hellboy::ui

// The UI manager stops ticking during long stretches of gameplay and movies.
// Sample on the guest swap thread, before the renderer consumes the frame.
void hellboy::Frame() {
    // Disposable Army's Lobster Johnson fires with X. Hellboy fires with LT.
    const auto world = ui::detail::Field(0x82D98188, 0);
    const bool playing = UpdateGameplayInput(ui::detail::Field(world, 56) == 6);
    fps::Observe(playing && !kernel::R8(0x82D9DB58));
    prompts::Update(PcPrompts(), playing);
}

// Text submitted by UIText only. Other callers include HUD and cinematic text.
PPC_FUNC(sub_8244B210) {
    if (ctx.lr == 0x823BBAB4 && hellboy::ui::Draw(ctx, base)) return;
    __imp__sub_8244B210(ctx, base);
}

// The manager skips its input routine when the final screen closes.
// Observe the layer stack after the whole update, including the empty case.
PPC_FUNC(sub_823B4840) {
    __imp__sub_823B4840(ctx, base);
    hellboy::ui::Tick(ctx, base, hellboy::ui::Active());
}

PPC_FUNC(sub_823B8780) {
    using namespace hellboy;
    using namespace hellboy::ui;
    // Left and Right are dispatched to the screen, Confirm to the button.
    if ((ctx.r[4] == 4 || ctx.r[4] == 5) && active && ctx.r[3] == active && Name(active) == "UIScreenSound") {
        const auto selected = detail::Field(Find(active, "UIButtonGroupSound"), 176);
        if (Name(selected) == "UIButtonPcSpeakers" && Visible(selected) && Enabled(selected)) {
            CycleSpeaker(ctx.r[4] == 4 ? -1 : 1);
            ctx.r[3] = 1;
            return;
        }
    }
    if (ctx.r[4] == 13 && active && Screen(ctx.r[3]) == active) {
        const auto name = Name(ctx.r[3]);
        if (name == "UIButtonPcSpeakers") {
            CycleSpeaker(1);
            ctx.r[3] = 1;
            return;
        }
        if (name == "UIButtonPcQuit") {
            editor = {active};
            editor.quit = true;
            ReadMenuInput(Mode::Edit, active);
            ctx.r[3] = 1;
            return;
        }
        if (name == "UIButtonPcGraphics" || name == "UIButtonPcBindings") {
            editor = {active, name == "UIButtonPcBindings"};
            if (editor.keys) {
                editor.row = editor.FirstBinding();  // Start on Move Forward so Left / Right still turn pages.
                bindings::Open();
            } else graphics::Open();
            ReadMenuInput(Mode::Edit, active);
            ctx.r[3] = 1;
            return;
        }
    }
    __imp__sub_823B8780(ctx, base);
}
