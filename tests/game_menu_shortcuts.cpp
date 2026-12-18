// Build with C++20 and vendor/SDL3/SDL/include on the include path. No SDL runtime needed.
#include "../apps/ymir-sdl3/src/app/input/game_menu.hpp"

#include <cassert>

int main() {
    using namespace app::input;
    GameMenuShortcuts menu;
    SDL_Event e{};
    e.key.type = SDL_EVENT_KEY_DOWN;
    e.key.scancode = SDL_SCANCODE_ESCAPE;
    assert(menu.Route(e, false, false, false) == MenuInput::Toggle);
    e.key.repeat = true;
    assert(menu.Route(e, true, false, false) == MenuInput::Consume);
    e.key.type = SDL_EVENT_KEY_UP;
    assert(menu.Route(e, true, false, true) == MenuInput::Consume);
    e.key.type = SDL_EVENT_KEY_DOWN;
    e.key.repeat = false;
    assert(menu.Route(e, true, false, true) == MenuInput::Toggle);
    e.key.type = SDL_EVENT_KEY_UP;
    assert(menu.Route(e, false, false, false) == MenuInput::Consume);

    // An Escape press that cancels capture cannot open the menu on repeat.
    e.key.type = SDL_EVENT_KEY_DOWN;
    assert(menu.Route(e, false, true, false) == MenuInput::Pass);
    assert(menu.Route(e, false, false, true) == MenuInput::Pass);
    e.key.repeat = true;
    assert(menu.Route(e, false, false, false) != MenuInput::Toggle);
    e.key.type = SDL_EVENT_KEY_UP;
    assert(menu.Route(e, false, false, false) == MenuInput::Pass);

    e.key.type = SDL_EVENT_KEY_DOWN;
    e.key.repeat = false;
    e.key.scancode = SDL_SCANCODE_F2;
    assert(menu.Route(e, false, false, false) == MenuInput::Pass);
    e.key.mod = SDL_KMOD_SHIFT;
    assert(menu.Route(e, false, false, false) == MenuInput::Pass);

    e.gbutton.type = SDL_EVENT_GAMEPAD_BUTTON_DOWN;
    e.gbutton.button = SDL_GAMEPAD_BUTTON_GUIDE;
    assert(menu.Route(e, false, true, false) == MenuInput::Consume);
    assert(menu.Route(e, false, false, false) == MenuInput::Toggle);
    assert(menu.Route(e, true, false, false) == MenuInput::Toggle);
    e.gbutton.type = SDL_EVENT_GAMEPAD_BUTTON_UP;
    assert(menu.Route(e, false, false, false) == MenuInput::Consume);
    e.gbutton.button = SDL_GAMEPAD_BUTTON_EAST;
    assert(menu.Route(e, true, false, false) == MenuInput::Pass);
}
