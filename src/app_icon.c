/* The paw as the window icon where the system does not take it from the
 * executable (app_icon.h). */
#include "app_icon.h"

#if !defined(_WIN32) && !defined(__ANDROID__)
#include "app_icon_png.h"
#endif

void mdr_set_window_icon(SDL_Window *window)
{
#if !defined(_WIN32) && !defined(__ANDROID__)
    SDL_IOStream *io = window ? SDL_IOFromConstMem(app_icon_png, sizeof app_icon_png) : NULL;
    SDL_Surface *icon = io ? SDL_LoadPNG_IO(io, true) : NULL;

    if (!icon || !SDL_SetWindowIcon(window, icon))
        SDL_Log("window icon not set: %s", SDL_GetError());
    SDL_DestroySurface(icon);
#else
    (void)window;
#endif
}
