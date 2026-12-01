/*
 * Skip logos (skip_logos in maddashrecomp.ini, the menu's Gameplay page).
 *
 * At boot the game plays a list of movies through 0x000A49F0: for each name
 * it formats "d:\media\gogames\gac\movies\%s", opens it with Bink and plays
 * it to the end or to a press, then returns when the list is done. The list
 * is Eidos.bik, then CD_Logo.bik. While one of those two plays,
 * src/hle/input_hle.c presses A on the first controller, the press that
 * skips a logo on the console, so the game's own skip runs. The presses
 * stop when the list returns, or when another movie of the list opens (the
 * intro is left to play).
 */

#include "recomp_types.h"
#include "guest/guest.h"

#include <SDL3/SDL.h>

static bool in_movies;      /* inside 0x000A49F0 */
static bool logo_open;      /* the last movie opened is a logo */

static bool path_ends(const char *s, const char *end)
{
    size_t n = SDL_strlen(s), m = SDL_strlen(end);
    return n >= m && SDL_strcasecmp(s + n - m, end) == 0;
}

/* Every file the game opens (guest.c's path hook). */
void mdr_guest_note_movie(const char *xbox_path)
{
    if (path_ends(xbox_path, ".bik"))
        logo_open = path_ends(xbox_path, "\\movies\\eidos.bik") || path_ends(xbox_path, "\\movies\\cd_logo.bik");
}

bool mdr_guest_logos_playing(void)
{
    return in_movies && logo_open;
}

/* The boot movies' player (the list at 0x0030994C, its count at 0x00309944) */
extern void sub_000A49F0_gen(void);
void sub_000A49F0(void)
{
    in_movies = true;
    sub_000A49F0_gen();
    in_movies = false;
    logo_open = false;
}
