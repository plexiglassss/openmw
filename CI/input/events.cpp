#include <SDL.h>

#include <cstdlib>
#include <dlfcn.h>
#include <unistd.h>

extern "C" int SDL_PollEvent(SDL_Event* event)
{
    static const auto next = reinterpret_cast<decltype(&SDL_PollEvent)>(dlsym(RTLD_NEXT, "SDL_PollEvent"));
    static const char* descriptorText = std::getenv("OPENMW_INPUT_FD");
    static const int descriptor = descriptorText == nullptr ? -1 : std::atoi(descriptorText);
    if (next(event))
        return 1;
    char command;
    if (read(descriptor, &command, 1) != 1)
        return 0;
    *event = {};
    const bool pressed = command >= 'A' && command <= 'Z';
    const char button = pressed ? command : command - 'a' + 'A';
    if (button == 'R' || button == 'L')
    {
        event->type = pressed ? SDL_MOUSEBUTTONDOWN : SDL_MOUSEBUTTONUP;
        event->button.button = button == 'R' ? SDL_BUTTON_RIGHT : SDL_BUTTON_LEFT;
        event->button.state = pressed ? SDL_PRESSED : SDL_RELEASED;
        event->button.clicks = 1;
    }
    else
    {
        event->type = pressed ? SDL_KEYDOWN : SDL_KEYUP;
        event->key.state = pressed ? SDL_PRESSED : SDL_RELEASED;
        event->key.keysym.scancode = button == 'E' ? SDL_SCANCODE_ESCAPE
            : button == 'C'                        ? SDL_SCANCODE_GRAVE
                                                   : SDL_SCANCODE_I;
        event->key.keysym.sym = SDL_GetKeyFromScancode(event->key.keysym.scancode);
    }
    return 1;
}
