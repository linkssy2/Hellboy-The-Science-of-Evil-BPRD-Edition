#pragma once

#include "kernel/kernel.h"
#include <string_view>

namespace hellboy::ui {
namespace detail {

inline uint32_t Field(uint32_t address, uint32_t offset) {
    if (!address || (address & 3) || address > UINT32_MAX - offset ||
        !kernel::g_base || !mem::IsCommitted(address + offset)) return 0;
    return kernel::R32(address + offset);
}

inline uint32_t Type(uint32_t widget) {
    return Field(Field(widget, 16), 28);
}

}  // namespace detail

// Views borrow guest memory for the duration of the UI callback.
inline std::string_view Text(uint32_t address) {
    if (!address || !kernel::g_base || !mem::IsCommitted(address)) return {};
    const auto* first = static_cast<const char*>(kernel::HostPtr(address));
    const uint32_t next = mem::kPage - (address & (mem::kPage - 1));
    for (uint32_t i = 0; i < mem::kPage; ++i) {
        if (i == next && (address + i < address || !mem::IsCommitted(address + i))) break;
        if (!first[i]) return {first, i};
    }
    return {};
}

inline std::string_view Name(uint32_t widget) {
    return Text(detail::Field(detail::Field(widget, 16), 20));
}

inline uint32_t Screen(uint32_t widget) {
    for (unsigned i = 0; widget && i < 32; ++i) {
        if (detail::Type(widget) == 2) return widget;
        widget = detail::Field(widget, 20);
    }
    return 0;
}

inline bool Visible(uint32_t widget) {
    return (detail::Field(widget, 36) & 1) != 0;
}

inline bool Enabled(uint32_t widget) {
    return (detail::Field(widget, 36) & 0x2002) == 2;
}

inline uint32_t Find(uint32_t root, std::string_view name) {
    // 823B85A0 traverses circular sibling lists in declaration order.
    unsigned remaining = 2048;
    auto visit = [&](auto& self, uint32_t widget, unsigned depth) -> uint32_t {
        if (!widget || !remaining) return 0;
        --remaining;
        if (Name(widget) == name) return widget;
        if (!depth) return 0;
        uint32_t child = detail::Field(widget, 24);
        for (uint32_t n = detail::Field(widget, 128); child && n && remaining; --n) {
            if (auto found = self(self, child, depth - 1)) return found;
            child = detail::Field(child, 32);
        }
        return 0;
    };
    return name.empty() ? 0 : visit(visit, root, 32);
}

inline uint32_t Active() {
    // 823B4840 updates four 56-byte layers. A modal blocks the primary
    // screen even while entering. Layers 1 and 2 hold secondary UI.
    const uint32_t modal = detail::Field(0x82D9D7E8, 216);
    const uint32_t screen = modal ? modal : detail::Field(0x82D9D7E8, 48);
    // Both the pause sheet and the Energy tutorial resume via GameContinue
    // (823C69B8). It clears the HUD flag before the layer is removed. The
    // tutorial gets no further UI tick to give the keyboard back to gameplay.
    const auto name = Name(screen);
    if ((name == "UIScreenHudMainMenu" || name == "UIScreenEnergy") && !kernel::R8(0x82D9DB58)) return 0;
    return detail::Type(screen) == 2 && detail::Field(screen, 192) == 1 &&
           Visible(screen) && Enabled(screen) ? screen : 0;
}

inline bool Select(PPCContext& ctx, uint32_t group, uint32_t child) {
    // Navigation (823B64E0) allows sliders to receive focus. Flag 0x20
    // blocks the separate button press at 823B6378, not selection.
    if (detail::Type(group) != 6 || detail::Type(child) != 7 || !Visible(group) || !Enabled(group) ||
        !(detail::Field(group, 36) & 0x4000) || detail::Field(child, 20) != group ||
        !Visible(child) || !Enabled(child) || (detail::Field(child, 36) & 0x400)) return false;
    const uint32_t screen = Active();
    if (!screen || Screen(group) != screen) return false;
    if (detail::Field(group, 176) == child) return true;

    // CallGuest creates a separate stack frame. Copy the register file too,
    // since the interrupted input routine still needs its volatile registers.
    PPCContext call = ctx;
    kernel::CallGuest(call, 0x823B5F60, {group, child, 0});
    return detail::Field(group, 176) == child;
}

}  // namespace hellboy::ui
