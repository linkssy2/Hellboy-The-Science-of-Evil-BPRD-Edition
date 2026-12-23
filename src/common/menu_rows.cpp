#include "cpu/ppc_ops.h"
#include "kernel/memory.h"
#include "input.h"

#include <cstring>
#include <new>

namespace {

// Relocated UIMD descriptors. Clone only the paths that receive native PC buttons.
struct alignas(16) Row {
    uint8_t button[0x70], style[0x50], text[0x60], child[4];
    char name[20], label[20];
};
struct Branch {
    uint8_t screen[0x54], parts[5 * 4], group[0x54], buttons[7 * 4];
};
struct Menu {
    uint8_t root[0x50], pages[56 * 4];
    Branch options, sound, main;
    Row rows[4];
};

uint32_t owner, storage;

// Each descriptor and pointer array fits within one page, possibly straddling its end.
bool Readable(uint32_t p, uint32_t size) {
    return p && p <= UINT32_MAX - size && mem::IsCommitted(p) && mem::IsCommitted(p + size - 1);
}

uint32_t Child(uint8_t* base, uint32_t parent, uint32_t count, uint32_t index,
               uint32_t type, const char* name) {
    if (!parent || PPC_LD32(parent + 68) != count || index >= count) return 0;
    const uint32_t list = PPC_LD32(parent + 64);
    if (!Readable(list, count * 4)) return 0;
    const uint32_t child = PPC_LD32(list + index * 4);
    if (!Readable(child, 0x70) || PPC_LD32(child + 28) != type) return 0;
    const uint32_t key = PPC_LD32(child + 20);
    const auto n = uint32_t(std::strlen(name) + 1);
    return Readable(key, n) && !std::memcmp(base + key, name, n) ? child : 0;
}

}  // namespace

// The loader has relocated the MDB. Both the sizing and construction passes need the new root.
void HellboyMenuRows(PPCContext& ctx, uint8_t* base) {
    const auto root = uint32_t(ctx.r[3]);
    if (storage || !Readable(root, 0x50)) return;
    const uint32_t pages = PPC_LD32(root + 68);
    if (pages != 56 && pages != 23) return;  // frontend_ui and ingame_ui
    const bool front = pages == 56;
    const uint32_t page = front ? 32 : 2, parts = front ? 4 : 3, part = parts - 2;
    const auto screen = Child(base, root, pages, page, 2, "UIScreenOptions");
    const auto group = Child(base, screen, parts, part, 6, "UIButtonGroupOptions");
    const uint32_t audioPage = front ? 33 : 4;
    const auto sound = Child(base, root, pages, audioPage, 2, "UIScreenSound");
    const auto sliders = Child(base, sound, parts, part, 6, "UIButtonGroupSound");
    const auto main = front ? Child(base, root, pages, 13, 2, "UIScreenSelectSingleOrMulti") : 0;
    const auto choices = Child(base, main, 5, 2, 6, "UIButtonGroupSelectSingleOrMulti");
    const auto button = Child(base, group, 5, 3, 7, "UIButton");  // Controls, unselected
    const auto text = Child(base, button, 1, 0, 5, "UIText");
    if (!text || PPC_LD32(text + 68) || !Readable(PPC_LD32(button), 0x50)) return;

    storage = mem::AllocSystem(sizeof(Menu));
    if (!storage) return;
    owner = uint32_t(ctx.r[31]);
    auto& menu = *new (base + storage) Menu;
    auto address = [base](const void* p) { return uint32_t(static_cast<const uint8_t*>(p) - base); };
    auto clone = [&](auto& dest, auto& list, uint32_t source) {
        std::memcpy(dest, base + source, sizeof dest);
        std::memcpy(list, base + PPC_LD32(source + 64), PPC_LD32(source + 68) * 4);
        ppc_st32(dest + 64, address(list));
    };
    clone(menu.root, menu.pages, root);
    auto branch = [&](Branch& dst, unsigned index, unsigned child, uint32_t src, uint32_t list) {
        clone(dst.screen, dst.parts, src);
        clone(dst.group, dst.buttons, list);
        ppc_st32(menu.pages + index * 4, address(dst.screen));
        ppc_st32(dst.parts + child * 4, address(dst.group));
    };
    auto append = [&](Branch& dst, unsigned i, float y, const auto& name, const auto& label) {
        auto& row = menu.rows[i];
        static_assert(sizeof name <= sizeof row.name && sizeof label <= sizeof row.label);
        clone(row.button, row.child, button);
        std::memcpy(row.style, base + PPC_LD32(button), sizeof row.style);
        std::memcpy(row.text, base + text, sizeof row.text);
        std::memcpy(row.name, name, sizeof name);
        std::memcpy(row.label, label, sizeof label);
        ppc_st32(row.button, address(row.style));
        ppc_stf32(row.style + 4, y);
        ppc_st32(row.button + 20, address(row.name));
        // The host handles press event 13. Drop the source row's callbacks and screen transition.
        ppc_st64(row.button + 12, 0);
        ppc_st64(row.button + 48, 0);
        ppc_st32(row.child, address(row.text));
        ppc_st32(row.text + 84, address(row.label));
        ppc_st32(row.text + 88, 0);  // literal text, no localization lookup
        const uint32_t index = PPC_LD32(address(dst.group) + 68);
        ppc_st32(dst.buttons + index * 4, address(row.button));
        ppc_st32(dst.group + 68, index + 1);
    };
    branch(menu.options, page, part, screen, group);
    append(menu.options, 0, front ? -201.f : -280.f, "UIButtonPcGraphics", "GRAPHICS");
    append(menu.options, 1, front ? -251.f : -330.f, "UIButtonPcBindings", "MOUSE & KEYBOARD");
    if (Child(base, sliders, 4, 3, 7, "UIButton")) {
        branch(menu.sound, audioPage, part, sound, sliders);
        append(menu.sound, 2, front ? -210.f : -246.f, "UIButtonPcSpeakers", "SPEAKERS");
    }
    if (Child(base, choices, 5, 4, 7, "UIButtonQuitDemo")) {
        branch(menu.main, 13, 2, main, choices);
        append(menu.main, 3, -200.f, "UIButtonPcQuit", "QUIT TO DESKTOP");
    }
    ctx.r[3] = storage;
}

// 823B526C runs once for a loaded manager, after the widget destructor and MDB release.
void HellboyFreeMenuRows(PPCContext& ctx, uint8_t*) {
    hellboy::SetMenuCursor({});
    hellboy::ReadMenuInput(hellboy::Mode::Play, 0);
    if (storage && owner == uint32_t(ctx.r[31])) {
        mem::FreeSystem(storage);
        storage = owner = 0;
    }
}
