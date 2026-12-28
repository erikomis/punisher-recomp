/*
 * The window's icon on the desktop hosts: the title bar and taskbar on
 * Windows (the .exe's own icon comes from assets/punisher.rc), the Dock on
 * macOS, where SDL sets the application's icon from the window's. The
 * picture is game/src/punisher_icon.h, drawn by scripts/make_icon.py.
 */
#include <SDL.h>
#include <stdio.h>
#include "punisher_icon.h"

void punisher_set_window_icon(SDL_Window *win)
{
    SDL_Surface *s;

    if (!win)
        return;
    /* Bytes R, G, B, A in memory: SDL's ABGR8888 on a little-endian CPU,
     * which is every host this runs on; SDL_PIXELFORMAT_RGBA32 says so. */
    s = SDL_CreateRGBSurfaceWithFormatFrom((void *)punisher_icon_rgba,
                                           PUNISHER_ICON_SIZE, PUNISHER_ICON_SIZE,
                                           32, PUNISHER_ICON_SIZE * 4,
                                           SDL_PIXELFORMAT_RGBA32);
    if (!s) {
        fprintf(stderr, "[WINDOW] no icon (%s)\n", SDL_GetError());
        return;
    }
    SDL_SetWindowIcon(win, s);
    SDL_FreeSurface(s);
}
