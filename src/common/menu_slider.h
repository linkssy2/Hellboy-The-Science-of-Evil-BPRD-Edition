#pragma once

#include "widgets.h"
#include <algorithm>
#include <bit>
#include <cmath>

namespace hellboy::ui {

inline bool Drag(PPCContext& ctx, uint32_t button, float guestX) {
    const uint32_t slider = Find(button, "UI_Slider");
    if (detail::Type(slider) != 8 || detail::Field(slider, 20) != button ||
        !Visible(slider) || !Enabled(slider) || slider > UINT32_MAX - 176 ||
        !mem::IsCommitted(slider + 176)) return false;

    // All settings tracks are centered, with unrotated, unit-scale parents.
    // 823BB310 draws the thumb at the left edge plus value * track width.
    const uint32_t group = detail::Field(button, 20);
    const uint32_t screen = detail::Field(group, 20);
    if (!screen || screen != Active() || detail::Field(group, 176) != button) return false;
    const auto x = [](uint32_t widget) { return std::bit_cast<float>(detail::Field(widget, 48)); };
    const float center = x(screen) + x(group) + x(button) + x(slider);
    const float width = std::bit_cast<float>(detail::Field(slider, 100));
    if (!std::isfinite(guestX) || !std::isfinite(center) || !std::isfinite(width) || width <= 0) return false;
    const float value = std::clamp(0.5f + (guestX - center) / width, 0.0f, 1.0f);

    // Mirror 823BB2DC so the original slider callback applies and saves the change.
    const uint32_t bits = std::bit_cast<uint32_t>(value);
    if (kernel::R32(slider + 176) != bits) {
        kernel::W32(slider + 176, bits);
        PPCContext call = ctx;
        kernel::CallGuest(call, 0x823B8780, {slider, 16});
    }
    return true;
}

}  // namespace hellboy::ui
