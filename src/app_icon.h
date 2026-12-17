/* The paw (tools/make_icon.py) as a window's icon. */
#pragma once
#include <SDL3/SDL.h>

/* Linux and other desktops: the icon from icons/app.png, built in. Windows
 * takes it from the executable's icon resource (icons/app.rc), Android from
 * its launcher icon: nothing to do there. */
void mdr_set_window_icon(SDL_Window *window);
