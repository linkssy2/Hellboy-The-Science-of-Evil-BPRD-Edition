#pragma once
#include <cstdint>
#include <string_view>

namespace input { struct Pad; }

namespace hellboy {
enum class Mode { Play, Title, Menu, Pause, Edit, Capture };
struct MenuInput {
    float x = -1, y = -1, clickX = -1, clickY = -1;
    bool moved = false, click = false, held = false, back = false;
    int wheel = 0, key = 0;
    uint16_t buttons = 0;
};
MenuInput ReadMenuInput(Mode mode, uint32_t screen);
void PressMenuButton(uint16_t button);
bool UpdateIntro(std::string_view screen, bool ready, bool modal, float movieTime, uint32_t titleState);
bool PcPrompts();
bool UpdateGameplayInput(bool disposableArmy);
struct MouseAim {
    float x = 0, y = 0;
    bool active = false;
};
MouseAim ReadMouseAim(uint32_t port);
void Frame();
void SetMenuCursor(std::string_view screen);
bool GuideOpen();
void ObserveGuidePad(int port, const input::Pad& pad);
void SetGuideOpen(bool open);  // called while drawing the Guide under UiLock

bool Message(void* window, uint32_t msg, uintptr_t wp, intptr_t lp, intptr_t* result);
void Pad(int port, input::Pad& pad, bool consume);
}
