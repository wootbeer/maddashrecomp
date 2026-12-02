/*
 * Display and video hooks the xboxrecomp kernel layer links against. Its
 * own xbox_video library (a Win32/Media Foundation window) is not built:
 * the picture is ours (src/gfx/renderer.c) and the movies are Bink's, drawn
 * by the game. These answer as "nothing playing" and do nothing else.
 */

#include <SDL3/SDL.h>

#include <stdint.h>

int xbox_VideoPlayFile(const char *host_path)
{
    static bool logged;
    if (!logged) {
        logged = true;
        SDL_Log("video: the kernel layer was asked to play %s (not supported)", host_path);
    }
    return -1;
}

int xbox_VideoIsPlaying(void)
{
    return 0;
}

void xbox_FramebufferWindowStart(void) {}
void xbox_FramebufferWindowSet(uint32_t va, uint32_t pitch) { (void)va; (void)pitch; }
void xbox_FramebufferWindowPresent(uint32_t va, uint32_t pitch) { (void)va; (void)pitch; }
void xbox_FramebufferWindowSetTitle(const uint16_t *name, int max_chars) { (void)name; (void)max_chars; }
void xbox_FramebufferWindowFrameStats(uint32_t draws) { (void)draws; }
