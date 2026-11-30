#include <cstdio>
#include <utility>

#include <SDL2/SDL.h>
#include <dlfcn.h>

extern "C" SDL_GLContext SDL_GL_CreateContext(SDL_Window* window)
{
    static bool rejected = false;
    if (!std::exchange(rejected, true))
    {
        std::fputs("Rejected OpenGL context\n", stderr);
        SDL_SetError("Injected OpenGL context failure");
        return nullptr;
    }
    const auto original = reinterpret_cast<decltype(&SDL_GL_CreateContext)>(dlsym(RTLD_NEXT, "SDL_GL_CreateContext"));
    return original(window);
}
