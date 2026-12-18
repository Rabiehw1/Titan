// Titan contributors, 2026-12-18. Reserve the game menu controls.
#pragma once

#include <SDL3/SDL_events.h>

namespace app::input {

enum class MenuInput { Pass, Consume, Toggle };

// Called before either ImGui or emulated inputs see the event. Guide is
// reserved even while binding controls. Escape still cancels a binding or
// backs out of a focused UI, including its matching release.
class GameMenuShortcuts {
public:
    MenuInput Route(const SDL_Event &event, bool menuOpen, bool capturing, bool keyboardInUse) {
        if ((event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN || event.type == SDL_EVENT_GAMEPAD_BUTTON_UP) &&
            event.gbutton.button == SDL_GAMEPAD_BUTTON_GUIDE) {
            return event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && !capturing ? MenuInput::Toggle : MenuInput::Consume;
        }
        if ((event.type != SDL_EVENT_KEY_DOWN && event.type != SDL_EVENT_KEY_UP) ||
            event.key.scancode != SDL_SCANCODE_ESCAPE) {
            return MenuInput::Pass;
        }
        if (event.type == SDL_EVENT_KEY_UP) {
            const bool claimed = m_escapeClaimed;
            m_escapeClaimed = false;
            return claimed ? MenuInput::Consume : MenuInput::Pass;
        }
        if (event.key.repeat) {
            return m_escapeClaimed ? MenuInput::Consume : MenuInput::Pass;
        }
        m_escapeClaimed = !capturing && (menuOpen || !keyboardInUse);
        return m_escapeClaimed ? MenuInput::Toggle : MenuInput::Pass;
    }

private:
    bool m_escapeClaimed = false;
};

} // namespace app::input
