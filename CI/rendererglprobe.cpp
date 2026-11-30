#include <cstdio>
#include <cstdlib>

#include <SDL2/SDL.h>
#include <SDL2/SDL_opengl.h>
#include <dlfcn.h>

namespace
{
    [[gnu::constructor]] void recordProbe()
    {
        std::fputs("OpenGL probe loaded\n", stderr);
    }
}

extern "C" const GLubyte* APIENTRY glGetString(GLenum name)
{
    if (SDL_GL_GetCurrentContext() == nullptr)
    {
        std::fputs("OpenGL probe has no current context\n", stderr);
        std::_Exit(86);
    }
    std::fputs("OpenGL probe has current context\n", stderr);
    const auto original = reinterpret_cast<decltype(&glGetString)>(dlsym(RTLD_NEXT, "glGetString"));
    return original(name);
}
