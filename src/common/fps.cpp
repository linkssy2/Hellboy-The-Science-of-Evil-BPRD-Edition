#include "fps.h"
#include "app/app.h"
#include "input.h"
#include "widgets.h"
#include "../../third_party/rexliveless/src/ui.h"
#include <toml++/toml.hpp>

#include <array>
#include <cstdio>

namespace hellboy::fps {
namespace {
enum class Position { Hidden, Right, Center };
std::atomic<Position> position{Position::Hidden};

struct History {
    std::array<float, 160> samples{};
    size_t next = 0, count = 0;
    double elapsed = 0, mean = 0;
    unsigned frames = 0;
    bool started = false;

    void Add(float ms) {
        // The first interval straddles a menu, load or renderer restart.
        if (!started || !(ms > 0 && ms <= 250)) {
            *this = {};
            started = true;
            return;
        }
        samples[next] = ms;
        next = (next + 1) % samples.size();
        count = std::min(count + 1, samples.size());
        ++frames;
        elapsed += ms;
        if (elapsed >= 500) {
            mean = elapsed / frames;
            elapsed = frames = 0;
        }
    }
};

void Draw(const History& history, Position where, const app::Viewport& view) {
    // Inset from the same 720p safe area as the health dial. Leave the
    // mirrored corner free for the second player in co-op.
    const float scale = view.height / 720.f;
    const float left = view.x + view.width * (where == Position::Center ? .5f : 1.f)
                     - scale * (where == Position::Center ? 100.f : 264.f);
    auto at = [=](float x, float y) {
        return ImVec2(std::round(left + scale * x), std::round(view.y + scale * (42 + y)));
    };
    auto* draw = ImGui::GetBackgroundDrawList();
    constexpr auto ash = IM_COL32(28, 23, 22, 231), brass = IM_COL32(174, 119, 73, 245);
    constexpr auto ember = IM_COL32(249, 125, 48, 255), ivory = IM_COL32(255, 231, 183, 255);
    const ImVec2 rim[] = {at(9,0), at(191,0), at(200,9), at(200,56), at(191,65), at(9,65), at(0,56), at(0,9)};
    draw->AddConvexPolyFilled(rim, 8, ash);
    draw->AddPolyline(rim, 8, IM_COL32(12, 8, 7, 220), ImDrawFlags_Closed, 4*scale);
    draw->AddPolyline(rim, 8, brass, ImDrawFlags_Closed, scale);
    draw->AddLine(at(11,1), at(189,1), IM_COL32(169, 52, 22, 255), 2*scale);
    for (float x : {7.f, 193.f}) {
        draw->AddCircleFilled(at(x,15), 2.3f*scale, brass);
        draw->AddCircleFilled(at(x,14), scale, ivory);
    }

    auto* font = rexglue_guide::ui::Semibold();
    auto label = [&](float right, float y, float size, ImU32 tint, const char* value) {
        const float w = font->CalcTextSizeA(size, 1000.f, 0, value).x;
        draw->AddText(font, size*scale, at(right - w, y), tint, value);
    };
    char rate[24] = "--", interval[24] = "--";
    if (history.mean > 0) {
        std::snprintf(rate, sizeof(rate), "%.1f", 1000 / history.mean);
        std::snprintf(interval, sizeof(interval), "%.1f", history.mean);
    }
    label(68, 3, 22, ivory, rate);
    label(95, 10, 14, ember, "FPS");
    label(161, 3, 22, ivory, interval);
    label(183, 10, 14, ember, "ms");

    // Constant 0–50 ms scale, with a bright tip when a hitch goes off scale.
    auto y = [](float ms) { return 57 - std::min(ms, 50.f) * .56f; };
    draw->AddRectFilled(at(27,28), at(190,59), IM_COL32(7, 5, 4, 180));
    label(24, 24, 12, ivory, "50");
    label(24, 50, 12, ivory, "0");
    for (int i = 0; i <= 3; ++i) {
        const float line = y(i * (50.f / 3));
        draw->AddLine(at(28,line), at(189,line), IM_COL32(166, 124, 94, 115), scale);
    }
    ImVec2 last;
    for (size_t i = 0; i < history.count; ++i) {
        const size_t index = (history.next + history.samples.size() - history.count + i) % history.samples.size();
        const float ms = history.samples[index];
        const auto point = at(189.f - float(history.count - i), y(ms));
        if (i) draw->AddLine(last, point, ember, 1.6f*scale);
        if (ms > 50 || i + 1 == history.count) draw->AddCircleFilled(point, 1.6f*scale, ivory);
        last = point;
    }
}
}  // namespace

void Load(const void* table) {
    enabled = (*static_cast<const toml::table*>(table))["show_fps"].value_exact<bool>().value_or(false);
}

void Save(void* table) {
    static_cast<toml::table*>(table)->insert_or_assign("show_fps", enabled.load());
}

void Observe(bool playing) {
    // Read guest state on the guest thread only. The avatar initially uses
    // a static transform while the stage is loading (see levels/inventory).
    if (!enabled || !playing) {
        position = Position::Hidden;
        return;
    }
    const auto read = ui::detail::Field;
    const auto world = read(0x82D98188, 0);
    const auto actor = read(read(0x82D98404, 0), 48);
    const auto transform = read(actor, 12);
    if (!world || read(world, 56) >= 8 || !transform || transform == 0x82D98420)
        position = Position::Hidden;
    else
        position = read(read(0x82D98408, 0), 48) ? Position::Center : Position::Right;
}

void Present() {
    static History history;
    const auto where = position.load();
    if (!enabled || where == Position::Hidden || GuideOpen()) {
        if (history.started) history = {};
        return;
    }
    const auto& io = ImGui::GetIO();
    const auto view = app::GuestViewport(io.DisplaySize.x, io.DisplaySize.y);
    if (view.height <= 0) {
        history = {};
        return;
    }
    // Win32 NewFrame samples QueryPerformanceCounter once per presentation.
    history.Add(io.DeltaTime * 1000);
    Draw(history, where, view);
}
}  // namespace hellboy::fps
