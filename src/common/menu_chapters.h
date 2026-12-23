#pragma once

#include "widgets.h"
#include <bit>

namespace hellboy::ui {

inline bool Chapter(PPCContext& ctx, uint32_t screen, float x, float y, bool click) {
    // UIScreenChapterSelect uses screen events, with no native button group.
    if (!screen || screen != Active() || screen != detail::Field(0x82D9DAA8, 0) ||
        Name(screen) != "UIScreenChapterSelect") return false;

    const bool left = x >= 72 && x <= 169;
    const bool edge = (left || (x >= 1120 && x <= 1185)) && y >= 40 && y <= 679;
    const bool photos = x >= 935 && x < 1120 && y >= 156 && y <= 664;
    if (!edge && !photos) return false;

    // Preserve the input gates at 823B7680 and the chapter navigation lock.
    if (!(detail::Field(screen, 36) & 0x8000) || !kernel::R8(0x82D9D99C) ||
        std::bit_cast<float>(kernel::R32(0x82D9D9A0)) > 0 || kernel::R8(0x82D9DAA4)) return true;

    PPCContext call = ctx;
    if (edge) {
        // One page per click. The guest resolves installed and DLC-only pages.
        if (click) kernel::CallGuest(call, 0x823B8780, {screen, left ? 4u : 5u});
        return true;
    }

    // The five overlapping photos use the ScribblePos centers in frontend_ui.
    // Split at their midpoints. Consume locked clicks to avoid starting the
    // previous selection, including when the whole chapter is unavailable.
    constexpr uint32_t state = 0x82D67280;
    const uint32_t page = kernel::R32(state + 8);
    if (!page || page == 7 || page >= 10) return false;
    const uint32_t mission = 1u + (y >= 283) + (y >= 378.5f) + (y >= 468) + (y >= 564);
    if (mission > kernel::R32(state)) return true;

    if (kernel::R32(state + 16) != mission) {
        // OnUp/OnDown update the selection and synchronize co-op in this order.
        kernel::CallGuest(call, 0x823C2148, {mission, 0});
        kernel::CallGuest(call, 0x823C1C20, {});
    }
    if (click && kernel::R8(state + 20) && kernel::R32(state + 16) == mission)
        kernel::CallGuest(call, 0x823B8780, {screen, 8});
    return true;
}

}  // namespace hellboy::ui
