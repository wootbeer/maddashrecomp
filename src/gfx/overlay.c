/*
 * Options overlay and frame counter.
 *
 * F1, or Back and Start together on a controller, opens the menu; the game
 * waits while it is open (the renderer holds it in Swap). Up/Down choose a
 * line, Left/Right (or A/Enter) change it, B/Escape/F1 close it. Changes take
 * effect at once (render scale and anti-aliasing from the next game frame)
 * and are saved when the menu closes.
 *
 * Text is SDL's built-in 8x8 debug font, drawn by a software renderer into a
 * surface, so no font or GPU code of our own is needed.
 */

#include "overlay.h"

#include "../config.h"
#include "../input_map.h"
/* MDR_LAUNCHER_ONLY: the build with no generated code (CMakeLists.txt),
 * the launcher alone, without the renderer, mixer or program. */
#ifndef MDR_LAUNCHER_ONLY
#include "renderer.h"
#include "../audio/mixer.h"
#include "guest/program.h"
#endif
#ifdef MDR_LAUNCHER_ONLY
/* No game: nothing widened (the launcher's menu is 4:3), no frame
 * generation running. */
float mdr_widescreen_ratio(void) { return 4.0f / 3.0f; }
bool mdr_widescreen_needs_restart(void) { return false; }
static bool mdr_gfx_lsfg_active(void) { return false; }
#endif
#ifdef MDR_HAVE_LSFG
#include "lsfg_present.h"
#endif

#include <stdio.h>
#include <string.h>

#ifdef __ANDROID__
#include "android/android_gpu.h"
#endif

enum { ITEM_SCALE, ITEM_MSAA, ITEM_ANISO, ITEM_ASPECT, ITEM_HUD, ITEM_FIT, ITEM_SOFT, ITEM_VSYNC, ITEM_RATE, ITEM_VOLUME,
       ITEM_FPS, ITEM_VSH, ITEM_FVF, ITEM_INTERP, ITEM_LSMODE, ITEM_LSDLL, ITEM_LOGOS, ITEM_LAUNCHER, ITEM_MULTI, ITEM_ASSIGN, ITEM_3D, ITEM_HRTF, ITEM_HEAD, ITEM_NIGHT,
       ITEM_TOUCH, ITEM_TOUCH_SIZE, ITEM_TOUCH_ALPHA, ITEM_CHARS, ITEM_LEVELS, ITEM_ABOUT, ITEM_CONTROLS, ITEM_CLOSE, ITEM_QUIT,
       /* the launcher's own */
       ITEM_START, ITEM_PICK, ITEM_GPU, ITEM_GPUDRV, ITEM_FULLSCREEN, ITEM_EXIT,
       /* Picture (present.frag) */
       ITEM_PIC_LOOK, ITEM_PIC_BLOOM, ITEM_PIC_BRIGHT, ITEM_PIC_CONTRAST, ITEM_PIC_GAMMA, ITEM_PIC_SAT, ITEM_PIC_RESET,
       /* links to the pages, and back */
       ITEM_GO_DISPLAY, ITEM_GO_PICTURE, ITEM_GO_SOUND, ITEM_GO_GAMEPLAY, ITEM_GO_ADVANCED, ITEM_GO_CHEATS, ITEM_GO_TOUCH,
       ITEM_BACK,
       ITEM_COUNT };

/* The menu is pages: a short main list (the game's, or the launcher's
 * before the game starts) of links, and a page per subject. */
enum { PAGE_MAIN, PAGE_DISPLAY, PAGE_PICTURE, PAGE_SOUND, PAGE_GAMEPLAY, PAGE_ADVANCED, PAGE_TOUCH, PAGE_CHEATS,
       PAGE_COUNT };
static const char *page_names[PAGE_COUNT] = { "OPTIONS", "DISPLAY", "PICTURE", "SOUND", "GAMEPLAY", "ADVANCED",
                                              "TOUCH", "CHEATS" };

#ifdef __ANDROID__
/* Touch controls, a page of their own under Controls. */
static const int game_main[] = { ITEM_GO_DISPLAY, ITEM_GO_SOUND, ITEM_GO_GAMEPLAY,
                                 ITEM_GO_ADVANCED, ITEM_GO_CHEATS, ITEM_CONTROLS, ITEM_GO_TOUCH, ITEM_CLOSE, ITEM_QUIT };
static const int launcher_main[] = { ITEM_START, ITEM_PICK, ITEM_GO_DISPLAY, ITEM_GO_SOUND,
                                     ITEM_GO_GAMEPLAY, ITEM_GO_ADVANCED, ITEM_GO_CHEATS, ITEM_CONTROLS, ITEM_GO_TOUCH, ITEM_EXIT };
#else
static const int game_main[] = { ITEM_GO_DISPLAY, ITEM_GO_SOUND, ITEM_GO_GAMEPLAY,
                                 ITEM_GO_ADVANCED, ITEM_GO_CHEATS, ITEM_CONTROLS, ITEM_CLOSE, ITEM_QUIT };
static const int launcher_main[] = { ITEM_START, ITEM_PICK, ITEM_GO_DISPLAY, ITEM_GO_SOUND,
                                     ITEM_GO_GAMEPLAY, ITEM_GO_ADVANCED, ITEM_GO_CHEATS, ITEM_CONTROLS, ITEM_EXIT };
#endif
/* Picture is a page under Display (page_back returns there). */
#ifdef __ANDROID__
/* Always fullscreen there: no Fullscreen line; and always in step with the
 * screen (apply_vsync, renderer.c): no VSync line. */
static const int display_game[] = { ITEM_SCALE, ITEM_MSAA, ITEM_ANISO, ITEM_ASPECT, ITEM_HUD, ITEM_FIT, ITEM_SOFT, ITEM_RATE,
                                    ITEM_PIC_BLOOM, ITEM_GO_PICTURE, ITEM_BACK };
static const int display_launcher[] = { ITEM_SCALE, ITEM_MSAA, ITEM_ANISO, ITEM_ASPECT, ITEM_HUD, ITEM_FIT, ITEM_SOFT,
                                        ITEM_RATE, ITEM_PIC_BLOOM, ITEM_GO_PICTURE, ITEM_BACK };
#else
static const int display_game[] = { ITEM_SCALE, ITEM_MSAA, ITEM_ANISO, ITEM_ASPECT, ITEM_HUD, ITEM_FIT, ITEM_SOFT, ITEM_VSYNC, ITEM_RATE,
                                    ITEM_PIC_BLOOM, ITEM_GO_PICTURE, ITEM_BACK };
static const int display_launcher[] = { ITEM_SCALE, ITEM_MSAA, ITEM_ANISO, ITEM_ASPECT, ITEM_HUD, ITEM_FIT, ITEM_FULLSCREEN, ITEM_SOFT,
                                        ITEM_VSYNC, ITEM_RATE, ITEM_PIC_BLOOM, ITEM_GO_PICTURE, ITEM_BACK };
#endif
static const int picture_items[] = { ITEM_PIC_LOOK, ITEM_PIC_BRIGHT, ITEM_PIC_CONTRAST, ITEM_PIC_GAMMA, ITEM_PIC_SAT,
                                     ITEM_PIC_RESET, ITEM_BACK };
static const int sound_items[] = { ITEM_VOLUME, ITEM_3D, ITEM_HRTF, ITEM_HEAD, ITEM_NIGHT, ITEM_BACK };
/* Not offered: vibration (Mad Dash never calls XInputSetState) and a movie
 * framing choice (its Bink movies are not marked for the renderer). Shadow
 * maps (Mad Dash has a 2048x1024 one) follow the render scale up to 4x;
 * shadows=low in the settings keeps them at the game's size. */
static const int gameplay_items[] = { ITEM_LOGOS, ITEM_LAUNCHER, ITEM_MULTI, ITEM_ASSIGN, ITEM_BACK };
/* Cheats: changes to what the game allows, none of them saved into the
 * game's own save (src/guest/unlocks.c). */
static const int cheats_items[] = { ITEM_CHARS, ITEM_LEVELS, ITEM_BACK };
/* Android's on-screen controls (src/android/touch_controls.c). */
static const int touch_items[] = { ITEM_TOUCH, ITEM_TOUCH_SIZE, ITEM_TOUCH_ALPHA, ITEM_BACK };
#ifdef __ANDROID__
/* As on PC, with the GPU driver line (Lossless.dll: the one chosen is
 * copied into the app, take_picked_dll). */
static const int advanced_game[] = { ITEM_INTERP, ITEM_LSMODE, ITEM_LSDLL, ITEM_VSH, ITEM_FVF, ITEM_FPS, ITEM_GPUDRV,
                                     ITEM_ABOUT, ITEM_BACK };
static const int advanced_launcher[] = { ITEM_INTERP, ITEM_LSMODE, ITEM_LSDLL, ITEM_VSH, ITEM_FVF, ITEM_FPS, ITEM_GPUDRV,
                                         ITEM_ABOUT, ITEM_BACK };
#else
static const int advanced_game[] = { ITEM_INTERP, ITEM_LSMODE, ITEM_LSDLL, ITEM_VSH, ITEM_FVF, ITEM_FPS, ITEM_ABOUT, ITEM_BACK };
static const int advanced_launcher[] = { ITEM_INTERP, ITEM_LSMODE, ITEM_LSDLL, ITEM_VSH, ITEM_FVF, ITEM_FPS, ITEM_GPU,
                                         ITEM_ABOUT, ITEM_BACK };
#endif

static bool launcher;               /* mdr_launcher_begin .. end */
static int launcher_choice;         /* MDR_LAUNCH_* picked, 0 none yet */
static const char *launcher_files;  /* the game files, as shown */
static bool launcher_files_ok;
static int page;                    /* PAGE_* shown */

static const int *page_items(int *n)
{
#define PAGE_OF(a) (*n = (int)SDL_arraysize(a), a)
    switch (page) {
    case PAGE_DISPLAY:  return launcher ? PAGE_OF(display_launcher) : PAGE_OF(display_game);
    case PAGE_PICTURE:  return PAGE_OF(picture_items);
    case PAGE_SOUND:    return PAGE_OF(sound_items);
    case PAGE_GAMEPLAY: return PAGE_OF(gameplay_items);
    case PAGE_ADVANCED: return launcher ? PAGE_OF(advanced_launcher) : PAGE_OF(advanced_game);
    case PAGE_TOUCH:    return PAGE_OF(touch_items);
    case PAGE_CHEATS:   return PAGE_OF(cheats_items);
    default:            return launcher ? PAGE_OF(launcher_main) : PAGE_OF(game_main);
    }
#undef PAGE_OF
}

static int nitems(void)
{
    int n;
    page_items(&n);
    return n;
}
#define ITEMS (page_items(&(int){ 0 }))
#define NITEMS nitems()

/* The Controls page: the player whose bindings are shown, a line per Xbox
 * button, then the mouse, reset and back. While a line waits for its new
 * key or controller button, capture is set. */
enum { CTL_PLAYER, CTL_BIND, CTL_MOUSE = CTL_BIND + MDR_IN_COUNT, CTL_MSPEED, CTL_RESET, CTL_BACK, CTL_COUNT };
static bool controls, capture;
static int ctl_player;      /* 0-3 */

/* A Controls line's row, on the page and for clicks. */
static float ctl_row(int i)
{
    return 0.75f + 3.25f + (float)i + (i >= CTL_BIND ? 1.25f : 0.0f) + (i >= CTL_MOUSE ? 0.75f : 0.0f);
}

static bool open_, dirty = true;
static SDL_AtomicInt swallow[MDR_PLAYERS];     /* the press that closed the menu, a port each, until let go */
static int selected;
static bool start_held, back_held;
static SDL_Surface *image;
static SDL_Renderer *painter;

/* Frame counter: frames presented in the last whole second. */
static Uint64 count_start;
static int counted, fps = -1;

bool mdr_overlay_open(void)
{
    return open_;
}

bool mdr_overlay_on_touch_page(void)
{
    return (open_ || launcher) && page == PAGE_TOUCH;
}

void mdr_launcher_begin(const char *files, bool ok)
{
    launcher = open_ = dirty = true;
    controls = capture = false;
    launcher_files = files;
    launcher_files_ok = ok;
    launcher_choice = MDR_LAUNCH_NONE;
    page = PAGE_MAIN;
    selected = ok ? 0 : 1;          /* no usable files: on Game files */
}

int mdr_launcher_poll(void)
{
    int c = launcher_choice;
    launcher_choice = MDR_LAUNCH_NONE;
    return c;
}

void mdr_launcher_end(void)
{
    launcher = open_ = false;
    dirty = true;
    mdr_settings_save();
    mdr_settings_log();     /* the start's line was written before the launcher */
}

static bool quit_armed;
static void ask_quit(void);

static void set_open(bool on)
{
    if (open_ == on)
        return;
    open_ = on;
    mdr_input_drop_taps();          /* the press that opened it is not the game's */
    dirty = true;
    quit_armed = false;
    if (on) {
        selected = 0;
        page = PAGE_MAIN;
        controls = capture = false;
    }
    else {
        for (int p = 0; p < MDR_PLAYERS; p++)
            SDL_SetAtomicInt(&swallow[p], 1);
        mdr_settings_save();
        mdr_settings_log();
    }
}

/* Frame generation steps: off, our blending (renderer.c), Lossless
 * Scaling's at 2x, 3x, 4x (lsfg_present.cpp). */
/* Off, our interpolation, then Lossless Scaling 2x-4x (where built). */
#ifdef __ANDROID__
#define FRAME_GEN_STEPS 1
#else
#define FRAME_GEN_STEPS 4
#endif

static int frame_gen_step(const mdr_settings *s)
{
    if (FRAME_GEN_STEPS == 1)
        return s->frame_interp ? 1 : 0;
    return s->lsfg_multiplier >= 2 ? s->lsfg_multiplier : s->frame_interp ? 1 : 0;
}

static void next_frame_gen(mdr_settings *s, int dir)
{
    int i = SDL_clamp(frame_gen_step(s) + dir, 0, FRAME_GEN_STEPS);
    s->frame_interp = i == 1;
    s->lsfg_multiplier = i >= 2 ? i : 1;
}

/* Lossless.dll from a file dialog: its answer can come on another thread,
 * so it waits here until the menu takes it. */
static char picked_dll[MDR_PATH_MAX];
static SDL_AtomicInt dll_picked;

static void SDLCALL dll_dialog_cb(void *userdata, const char *const *files, int filter)
{
    (void)userdata;
    (void)filter;
    if (files && files[0]) {
        SDL_strlcpy(picked_dll, files[0], sizeof picked_dll);
        SDL_SetAtomicInt(&dll_picked, 1);
        SDL_Log("overlay: Lossless.dll chosen: %s", files[0]);
    } else {
        SDL_Log("overlay: Lossless.dll: %s", files ? "nothing chosen" : SDL_GetError());
    }
}

static void pick_dll(void)
{
    static const SDL_DialogFileFilter filters[] = { { "Lossless.dll", "dll" }, { "All files", "*" } };
    SDL_ShowOpenFileDialog(dll_dialog_cb, NULL, NULL, filters, SDL_arraysize(filters), NULL, false);
}

/* Android: a custom GPU driver (src/android/android_gpu.c), a zip or .so
 * from the system's picker, installed by the app when the menu takes it. */
static char picked_driver[MDR_PATH_MAX];
static SDL_AtomicInt driver_picked;
enum { DRIVER_NONE, DRIVER_NEW, DRIVER_BAD, DRIVER_SYSTEM };
static int driver_note;             /* what the help line says after a choice */

static void SDLCALL driver_dialog_cb(void *userdata, const char *const *files, int filter)
{
    (void)userdata;
    (void)filter;
    if (files && files[0]) {
        SDL_strlcpy(picked_driver, files[0], sizeof picked_driver);
        SDL_SetAtomicInt(&driver_picked, 1);
    }
}

static void pick_driver(void)
{
    SDL_ShowOpenFileDialog(driver_dialog_cb, NULL, NULL, NULL, 0, NULL, false);
}

static void take_picked_driver(void)
{
#ifdef __ANDROID__
    char name[64], err[256];

    if (!SDL_GetAtomicInt(&driver_picked))
        return;
    SDL_SetAtomicInt(&driver_picked, 0);
    if (mdr_android_gpu_driver_install(picked_driver, name, sizeof name, err, sizeof err)) {
        SDL_strlcpy(mdr_settings_get()->gpu_driver, name, sizeof mdr_settings_get()->gpu_driver);
        driver_note = DRIVER_NEW;
        SDL_Log("overlay: GPU driver %s installed; used from the next start", name);
        mdr_settings_save();
    } else {
        driver_note = DRIVER_BAD;
        SDL_Log("overlay: GPU driver not installed: %s", err);
    }
    dirty = true;
#endif
}

#ifdef __ANDROID__
/* Android's picker answers with a content:// link, which the frame
 * generator (it opens a file) cannot read: the DLL is copied into the
 * app's own lossless_scaling/Lossless.dll, where it looks first. */
static bool copy_dll_in(const char *from, char *to, size_t len)
{
    size_t size = 0;
    void *data = SDL_LoadFile(from, &size);
    bool ok = false;

    snprintf(to, len, "%slossless_scaling", mdr_data_dir());
    SDL_CreateDirectory(to);
    snprintf(to, len, "%slossless_scaling/Lossless.dll", mdr_data_dir());
    if (data && size)
        ok = SDL_SaveFile(to, data, size);
    SDL_Log("overlay: Lossless.dll %s (%zu bytes)%s%s", ok ? "copied into the app" : "not copied", size,
            ok ? "" : ": ", ok ? "" : SDL_GetError());
    SDL_free(data);
    return ok;
}
#endif

static void take_picked_dll(void)
{
    take_picked_driver();
    if (SDL_GetAtomicInt(&dll_picked)) {
        char path[MDR_PATH_MAX];
        SDL_SetAtomicInt(&dll_picked, 0);
        SDL_strlcpy(path, picked_dll, sizeof path);
#ifdef __ANDROID__
        if (!copy_dll_in(picked_dll, path, sizeof path))
            path[0] = 0;
#endif
        SDL_strlcpy(mdr_settings_get()->lsfg_dll, path, sizeof mdr_settings_get()->lsfg_dll);
        dirty = true;
        mdr_settings_save();
    }
}

/* Anti-aliasing steps: off, FXAA (cheap, on the finished frame), then
 * MSAA 2x, 4x, 8x. */
static void next_aa(mdr_settings *s, int dir)
{
    static const struct { int msaa; bool fxaa; } steps[] = { { 1, false }, { 1, true }, { 2, false }, { 4, false },
                                                              { 8, false } };
    int i = 0, n = (int)SDL_arraysize(steps);
    while (i < n - 1 && !(steps[i].msaa == s->msaa && steps[i].fxaa == (s->fxaa && s->msaa == 1)))
        i++;
    i = SDL_clamp(i + dir, 0, n - 1);
    s->msaa = steps[i].msaa;
    s->fxaa = steps[i].fxaa;
}

static int index_of(int item);

/* To a page, on its first line; back to the main list (Picture: to Display), on that page's link. */
static void go_page(int p)
{
    page = p;
    selected = 0;
    dirty = true;
}

static void page_back(void)
{
    static const int link[PAGE_COUNT] = { 0, ITEM_GO_DISPLAY, ITEM_GO_PICTURE, ITEM_GO_SOUND, ITEM_GO_GAMEPLAY,
                                          ITEM_GO_ADVANCED, ITEM_GO_TOUCH, ITEM_GO_CHEATS };
    int from = page;
    page = from == PAGE_PICTURE ? PAGE_DISPLAY : PAGE_MAIN;
    selected = index_of(link[from]);
    dirty = true;
}

/* Settings with nothing to act on while a second program runs (Orta
 * Recomp's pd1 drew its own picture). Mad Dash Racing has one program, so
 * nothing is greyed; kept for a second one. */
static bool item_inactive(int item)
{
#ifdef MDR_LAUNCHER_ONLY
    return false;
#else
    if (launcher || mdr_program_active() == MDR_PROGRAM_MAIN)
        return false;
#endif
    switch (item) {
    case ITEM_SCALE: case ITEM_ANISO: case ITEM_ASPECT: case ITEM_HUD:
    case ITEM_VSH: case ITEM_FVF: case ITEM_INTERP: case ITEM_RATE:
    case ITEM_LOGOS:
        return true;
    default:
        return false;
    }
}

/* Change the selected line by one step: dir -1 or +1. */
static void change(int dir)
{
    mdr_settings *s = mdr_settings_get();

    if (item_inactive(ITEMS[selected]))
        return;
    switch (ITEMS[selected]) {
    case ITEM_START:  if (dir > 0 && launcher_files_ok) launcher_choice = MDR_LAUNCH_START; break;
    case ITEM_PICK:   if (dir > 0) launcher_choice = MDR_LAUNCH_PICK; break;
    case ITEM_EXIT:   if (dir > 0) launcher_choice = MDR_LAUNCH_EXIT; break;
    case ITEM_FULLSCREEN: s->fullscreen = !s->fullscreen; break;
    case ITEM_GPU:    break;      /* Vulkan only, for now: the shaders are SPIR-V */
    case ITEM_SCALE: {
        /* 1x, 1.5x (for integrated graphics, between 1x and 2x's four
         * times the pixels), then whole steps to 8x; in halves. */
        static const int steps[] = { 2, 3, 4, 6, 8, 10, 12, 14, 16 };
        int i = 0, n = (int)SDL_arraysize(steps);
        while (i < n - 1 && steps[i] < s->render_scale2)
            i++;
        s->render_scale2 = steps[SDL_clamp(i + dir, 0, n - 1)];
        break;
    }
    case ITEM_MSAA:   next_aa(s, dir); break;
    case ITEM_ANISO: {      /* off, 2x, 4x, 8x, 16x */
        int i = s->anisotropy >= 16 ? 4 : s->anisotropy >= 8 ? 3 : s->anisotropy >= 4 ? 2 : s->anisotropy >= 2 ? 1 : 0;
        i = SDL_clamp(i + dir, 0, 4);
        s->anisotropy = 1 << i;
        break;
    }
    case ITEM_ASPECT: s->aspect = (s->aspect + MDR_ASPECT_COUNT + dir) % MDR_ASPECT_COUNT; break;
    case ITEM_FIT:    s->fit = (s->fit + MDR_FIT_COUNT + dir) % MDR_FIT_COUNT; break;
    case ITEM_HUD:    s->hud_edges = !s->hud_edges; break;
    case ITEM_SOFT:   s->soft_filter = !s->soft_filter; break;
    case ITEM_VOLUME: s->master_volume = SDL_clamp(s->master_volume + 5 * dir, 0, 100); break;
    case ITEM_CHARS:  s->unlock_characters = !s->unlock_characters; break;
    case ITEM_LEVELS: s->unlock_levels = !s->unlock_levels; break;
    case ITEM_LOGOS:  s->skip_logos = !s->skip_logos; break;
    case ITEM_MULTI:  s->local_multiplayer = !s->local_multiplayer; break;
    case ITEM_ASSIGN:
        if (dir > 0) {
            s->local_multiplayer = true;
            mdr_players_assign_start();
        } else {
            mdr_players_auto();
        }
        break;
    case ITEM_LAUNCHER: s->skip_launcher = !s->skip_launcher; break;
    case ITEM_VSYNC:  s->vsync = (s->vsync + (dir < 0 ? 2 : 1)) % 3; break;
    case ITEM_RATE:   s->fps30 = !s->fps30; break;
    case ITEM_TOUCH:  s->touch_buttons = (s->touch_buttons + MDR_TOUCH_COUNT + dir) % MDR_TOUCH_COUNT; break;
    case ITEM_TOUCH_SIZE: s->touch_size = SDL_clamp(s->touch_size + 10 * dir, 90, 130); break;
    case ITEM_TOUCH_ALPHA: s->touch_opacity = SDL_clamp(s->touch_opacity + 5 * dir, 10, 100); break;
    case ITEM_3D:
        s->audio_out = (s->audio_out + MDR_AUDIO_COUNT + dir) % MDR_AUDIO_COUNT;
#ifndef MDR_LAUNCHER_ONLY
        mdr_mixer_apply_output();
#endif
        break;
    case ITEM_HRTF:   s->hrtf = !s->hrtf; break;
    case ITEM_HEAD: {
        int at = 0;
        while (at < MDR_HEAD_SIZES - 1 && mdr_head_sizes[at] != s->head_size)
            at++;
        s->head_size = mdr_head_sizes[(at + MDR_HEAD_SIZES + dir) % MDR_HEAD_SIZES];
        break;
    }
    case ITEM_NIGHT:  s->night_mode = (s->night_mode + 3 + dir) % 3; break;
    case ITEM_FPS:    s->show_fps = !s->show_fps; break;
    case ITEM_VSH:    s->gpu_vertex = !s->gpu_vertex; break;
    case ITEM_FVF:    s->gpu_fixed = !s->gpu_fixed; break;
    case ITEM_INTERP: next_frame_gen(s, dir); break;
    case ITEM_LSMODE: s->lsfg_performance = !s->lsfg_performance; break;
    case ITEM_LSDLL:  if (dir > 0) pick_dll(); else s->lsfg_dll[0] = 0; break;
    case ITEM_GPUDRV:
        if (dir > 0)
            pick_driver();
        else if (s->gpu_driver[0]) {
            s->gpu_driver[0] = 0;
            driver_note = DRIVER_SYSTEM;
        }
        break;
    case ITEM_ABOUT:  break;        /* says who made it (its help), nothing to change */
    case ITEM_CONTROLS: if (dir > 0) { controls = true; selected = 0; } break;
    case ITEM_CLOSE:  if (dir > 0) set_open(false); break;
    case ITEM_QUIT:   if (dir > 0) ask_quit(); break;
    case ITEM_PIC_LOOK:     s->picture_crt = !s->picture_crt; break;
    case ITEM_PIC_BLOOM:    s->bloom = SDL_clamp(s->bloom + dir, 0, 2); break;
    case ITEM_PIC_BRIGHT:   s->pic_brightness = SDL_clamp(s->pic_brightness + 5 * dir, -50, 50); break;
    case ITEM_PIC_CONTRAST: s->pic_contrast = SDL_clamp(s->pic_contrast + 5 * dir, 50, 150); break;
    case ITEM_PIC_GAMMA:    s->pic_gamma = SDL_clamp(s->pic_gamma + 5 * dir, 50, 200); break;
    case ITEM_PIC_SAT:      s->pic_saturation = SDL_clamp(s->pic_saturation + 5 * dir, 0, 200); break;
    case ITEM_PIC_RESET:
        if (dir > 0) {
            s->picture_crt = false;
            s->bloom = 0;
            s->pic_brightness = 0;
            s->pic_contrast = s->pic_gamma = s->pic_saturation = 100;
        }
        break;
    case ITEM_GO_DISPLAY:  if (dir > 0) go_page(PAGE_DISPLAY); break;
    case ITEM_GO_PICTURE:  if (dir > 0) go_page(PAGE_PICTURE); break;
    case ITEM_GO_SOUND:    if (dir > 0) go_page(PAGE_SOUND); break;
    case ITEM_GO_GAMEPLAY: if (dir > 0) go_page(PAGE_GAMEPLAY); break;
    case ITEM_GO_ADVANCED: if (dir > 0) go_page(PAGE_ADVANCED); break;
    case ITEM_GO_TOUCH:    if (dir > 0) go_page(PAGE_TOUCH); break;
    case ITEM_GO_CHEATS:   if (dir > 0) go_page(PAGE_CHEATS); break;
    case ITEM_BACK:        if (dir > 0) page_back(); break;
    }
    dirty = true;
}

static int index_of(int item)
{
    for (int i = 0; i < NITEMS; i++)
        if (ITEMS[i] == item)
            return i;
    return 0;
}

/* Quit game asks twice (quit_armed): the game keeps only what it last
 * saved. Moving off the line, or closing the menu, takes the first press
 * back. */

static void ask_quit(void)
{
    SDL_Event ev;

    if (!quit_armed) {
        quit_armed = true;
        dirty = true;
        return;
    }
    /* As closing the window: settings saved, then the process ends. */
    SDL_zero(ev);
    ev.type = SDL_EVENT_QUIT;
    SDL_PushEvent(&ev);
}

static void move(int dir)
{
    int n = controls ? CTL_COUNT : NITEMS;
    quit_armed = false;
    selected = (selected + n + dir) % n;
    dirty = true;
}

/* Controls page: OK on a button waits for its new key or controller input;
 * Left clears the line's key and controller input. */
static void control_act(int a, int dir)
{
    mdr_settings *st = mdr_settings_get();

    if (selected == CTL_PLAYER) {
        ctl_player = (ctl_player + MDR_PLAYERS + (dir < 0 ? -1 : 1)) % MDR_PLAYERS;
    } else if (selected == CTL_MOUSE) {
        st->mouse_aim = !st->mouse_aim;
    } else if (selected == CTL_MSPEED) {
        st->mouse_speed = SDL_clamp(st->mouse_speed + 10 * dir, 10, 400);
    } else if (selected == CTL_BACK || (a < 0 && dir < 0 && selected >= CTL_MOUSE)) {
        controls = false;
        page = PAGE_MAIN;
        selected = index_of(ITEM_CONTROLS);
    } else if (selected == CTL_RESET) {
        if (dir > 0)
            mdr_input_reset_player(ctl_player);
    } else if (dir > 0) {
        capture = true;
    } else {
        mdr_binding *b = &mdr_input_bindings_for(ctl_player)[selected - CTL_BIND];
        b->key = SDL_SCANCODE_UNKNOWN;
        b->pad = -1;
        b->mouse = 0;
    }
    dirty = true;
}

/* A gamepad button or key, mapped to a menu action. */
enum { ACT_NONE, ACT_UP, ACT_DOWN, ACT_LEFT, ACT_RIGHT, ACT_OK, ACT_BACK };

static void act(int a)
{
    if (controls) {
        switch (a) {
        case ACT_UP:    move(-1); break;
        case ACT_DOWN:  move(+1); break;
        case ACT_LEFT:  control_act(-1, -1); break;
        case ACT_RIGHT: case ACT_OK: control_act(0, +1); break;
        case ACT_BACK:  controls = false; page = PAGE_MAIN; selected = index_of(ITEM_CONTROLS); dirty = true; break;
        }
        return;
    }
    switch (a) {
    case ACT_UP:    move(-1); break;
    case ACT_DOWN:  move(+1); break;
    case ACT_LEFT:  change(-1); break;
    case ACT_RIGHT: change(+1); break;
    case ACT_OK:    change(+1); break;
    case ACT_BACK:
        if (page != PAGE_MAIN)
            page_back();
        else if (!launcher)
            set_open(false);
        break;
    }
}

/* While a Controls line waits: the next key or controller input is its new
 * binding (Escape cancels). True: the event was taken. */
static bool capture_event(const SDL_Event *ev)
{
    mdr_binding *b = &mdr_input_bindings_for(ctl_player)[selected - CTL_BIND];

    if (ev->type == SDL_EVENT_KEY_DOWN && !ev->key.repeat) {
        if (ev->key.key != SDLK_ESCAPE && ev->key.key != SDLK_F1)
            b->key = ev->key.scancode;
    } else if (ev->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) {
        b->pad = ev->gbutton.button;
    } else if (ev->type == SDL_EVENT_MOUSE_BUTTON_DOWN && ev->button.button >= 1 && ev->button.button <= 5) {
        b->mouse = ev->button.button;     /* left, middle, right, side buttons (x1, x2) */
    } else if (ev->type == SDL_EVENT_GAMEPAD_AXIS_MOTION &&
               (ev->gaxis.axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER || ev->gaxis.axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) &&
               ev->gaxis.value > 16000) {
        b->pad = MDR_PAD_AXIS + ev->gaxis.axis;
    } else {
        return ev->type == SDL_EVENT_GAMEPAD_BUTTON_UP || ev->type == SDL_EVENT_KEY_UP ||
               ev->type == SDL_EVENT_GAMEPAD_AXIS_MOTION || ev->type == SDL_EVENT_MOUSE_BUTTON_UP;
    }
    capture = false;
    dirty = true;
    return true;
}

static bool is_link(int item)
{
    return item == ITEM_START || item == ITEM_EXIT || item == ITEM_CLOSE || item == ITEM_QUIT || item == ITEM_BACK ||
           item == ITEM_LSDLL || item == ITEM_GPUDRV || item == ITEM_ABOUT ||
           item == ITEM_PIC_RESET || item == ITEM_PICK || item == ITEM_GPU || item == ITEM_CONTROLS ||
           (item >= ITEM_GO_DISPLAY && item <= ITEM_GO_TOUCH);
}
static float cols = 40;     /* the layer's width in characters: more in 16:9 (drawn narrower) */
static bool building;       /* shaders are being made: a note in a corner while playing */

/* Clicks and taps (src/gfx/overlay.h, mdr_overlay_set_rect): where the
 * layer is in the window, the size of a character cell on it, and where
 * draw_menu last put the panel and its lines, in cells. */
static float shown_x, shown_y, shown_w, shown_h;
static float cell_w = 16.0f, cell_h = 16.0f;    /* SCALE * CHAR, narrower in widescreen */
static float menu_x0, menu_y0, menu_w, menu_h, menu_step;

void mdr_overlay_set_rect(float x, float y, float w, float h)
{
    shown_x = x;
    shown_y = y;
    shown_w = w;
    shown_h = h;
}

static float value_of(int item, char *v, size_t n);

/* A tap on a slider's bar (or just past its ends): chooses the line and
 * moves its value to the tapped place, a step at a time while each step
 * brings it nearer. False when the tap is elsewhere or not on a slider. */
static bool slide_to(int item, int line, float col)
{
    char v[64];
    float bx = menu_x0 + menu_w - 16, bw = 9;
    float t, now;

    if (value_of(item, v, sizeof v) < 0.0f || col < bx - 1.5f || col >= bx + bw + 1.5f)
        return false;
    quit_armed = false;
    selected = line;
    dirty = true;
    t = SDL_clamp((col - bx) / bw, 0.0f, 1.0f);
    for (int k = 0; k < 400; k++) {
        int dir;
        float next;

        now = value_of(item, v, sizeof v);
        dir = t > now ? +1 : -1;
        change(dir);
        next = value_of(item, v, sizeof v);
        if (SDL_fabsf(next - t) >= SDL_fabsf(now - t)) {
            if (next != now)
                change(-dir);           /* that step went past: back */
            break;
        }
    }
    return true;
}

/* A click or tap at (x, y), in the window's points (SDL makes a tap a
 * click; touch says it was one): the line under it is chosen, and a way
 * somewhere (a page, Start, Back) taken. On the chosen line's value a
 * click's left or right half changes it down or up; a tap's half of the
 * whole line does, a bigger target, and a tap on a slider's bar sets it
 * there. Off the panel a click goes back; a tap, easily a miss, does
 * nothing. */
static void click(SDL_WindowID id, float x, float y, bool touch)
{
    SDL_Window *win = SDL_GetWindowFromID(id);
    float d = win ? SDL_GetWindowPixelDensity(win) : 1.0f;
    float col, row;
    int n, i;
    const int *items;

    if (shown_w <= 0 || shown_h <= 0)
        return;
    x = (x * d - shown_x) / shown_w * MDR_OVERLAY_W;
    y = (y * d - shown_y) / shown_h * MDR_OVERLAY_H;
    col = x / cell_w;
    row = y / cell_h;
    if (controls) {
        const float w = 38, x0 = (cols - w) / 2;
        for (i = 0; i < CTL_COUNT; i++) {
            float ry = ctl_row(i);
            if (col >= x0 && col < x0 + w && row >= ry - 0.0625f && row < ry + 1.0625f)
                break;
        }
        if (i == CTL_COUNT) {
            if (!touch)
                act(ACT_BACK);
        } else if (i == selected) {
            act(ACT_OK);
        } else {
            selected = i;
            dirty = true;
        }
        return;
    }
    if (col < menu_x0 || col >= menu_x0 + menu_w || row < menu_y0 || row >= menu_y0 + menu_h) {
        if (!touch)
            act(ACT_BACK);
        return;
    }
    items = page_items(&n);
    i = (int)SDL_floorf((row - (menu_y0 + 4.0f - 0.4f)) / menu_step);
    if (i < 0 || i >= n)
        return;
    if (touch && slide_to(items[i], i, col))
        return;
    if (i != selected) {
        quit_armed = false;
        selected = i;
        dirty = true;
        if (!is_link(items[i]) && items[i] != ITEM_QUIT)
            return;                 /* chosen; a second tap, or one on its value, changes it */
    }
    if (is_link(items[i]) || items[i] == ITEM_QUIT)
        act(ACT_OK);
    else if (touch)
        change(col < menu_x0 + menu_w / 2 ? -1 : +1);
    else if (col >= menu_x0 + menu_w - 16)
        change(col < menu_x0 + menu_w - 8 ? -1 : +1);
    else
        change(+1);
}

bool mdr_overlay_event(const SDL_Event *ev)
{
    if (open_ && capture)
        return capture_event(ev);
    if (open_ && mdr_players_assigning() >= 0) {
        bool taken = mdr_players_assign_event(ev);
        dirty = true;
        return taken || ev->type == SDL_EVENT_MOUSE_BUTTON_DOWN || ev->type == SDL_EVENT_MOUSE_BUTTON_UP;
    }
    if (ev->type == SDL_EVENT_KEY_DOWN) {
        SDL_Keycode k = ev->key.key;
        if (k == SDLK_F1 && !ev->key.repeat) {
            if (!launcher)
                set_open(!open_);
            return true;
        }
        if (!open_)
            return false;
        act(k == SDLK_UP ? ACT_UP : k == SDLK_DOWN ? ACT_DOWN : k == SDLK_LEFT ? ACT_LEFT
            : k == SDLK_RIGHT ? ACT_RIGHT : k == SDLK_RETURN || k == SDLK_SPACE ? ACT_OK
            : k == SDLK_ESCAPE || k == SDLK_BACKSPACE ? ACT_BACK : ACT_NONE);
        return true;
    }
    if (ev->type == SDL_EVENT_MOUSE_BUTTON_DOWN || ev->type == SDL_EVENT_MOUSE_BUTTON_UP) {
        if (!open_)
            return false;
        if (ev->type == SDL_EVENT_MOUSE_BUTTON_DOWN && ev->button.button == SDL_BUTTON_LEFT)
            click(ev->button.windowID, ev->button.x, ev->button.y, ev->button.which == SDL_TOUCH_MOUSEID);
        return true;
    }
    if (ev->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN || ev->type == SDL_EVENT_GAMEPAD_BUTTON_UP) {
        bool down = ev->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN;
        Uint8 b = ev->gbutton.button;

        if (b == SDL_GAMEPAD_BUTTON_START)
            start_held = down;
        if (b == SDL_GAMEPAD_BUTTON_BACK)
            back_held = down;
        if (down && start_held && back_held) {
            if (!launcher)
                set_open(!open_);
            return true;
        }
        if (!open_ || !down)
            return open_;
        act(b == SDL_GAMEPAD_BUTTON_DPAD_UP ? ACT_UP : b == SDL_GAMEPAD_BUTTON_DPAD_DOWN ? ACT_DOWN
            : b == SDL_GAMEPAD_BUTTON_DPAD_LEFT ? ACT_LEFT : b == SDL_GAMEPAD_BUTTON_DPAD_RIGHT ? ACT_RIGHT
            : b == SDL_GAMEPAD_BUTTON_SOUTH ? ACT_OK : b == SDL_GAMEPAD_BUTTON_EAST ? ACT_BACK : ACT_NONE);
        return true;
    }
    return false;
}

void mdr_overlay_frame(void)
{
    Uint64 now = SDL_GetTicks();

    take_picked_dll();
    {   /* "Building shaders" while the renderer makes them (more than half a
         * second of it, so a single quick one shows nothing) */
        static Uint64 since;
#ifdef MDR_LAUNCHER_ONLY
        bool b = false;
#else
        bool b = mdr_gfx_building();
#endif
        bool show;
        if (!b)
            since = 0;
        else if (!since)
            since = now;
        show = b && now - since >= 500;
        if (show != building) {
            building = show;
            dirty = true;
        }
    }

    if (!count_start)
        count_start = now;
    counted++;
    if (now - count_start >= 1000) {
        int f = (int)((Uint64)counted * 1000 / (now - count_start));
        if (f != fps)
            dirty = true;
        fps = f;
        counted = 0;
        count_start = now;
    }
}

bool mdr_overlay_visible(void)
{
    return open_ || mdr_settings_get()->show_fps || building;
}

bool mdr_overlay_blocks_input(int port, bool any_pressed)
{
    if (open_)
        return true;
    if (SDL_GetAtomicInt(&swallow[port]) && any_pressed)
        return true;
    SDL_SetAtomicInt(&swallow[port], 0);
    return false;
}

/* ── Drawing ─────────────────────────────────────────────────────────── */

#define SCALE 2.0f      /* 8x8 font at 16x16 on the 640x480 image */
#define CHAR  8.0f      /* in unscaled units: the layer is 40 x 30 of them */
#define SMALL 0.75f     /* the FPS counter's and the shader note's size, of the menu's */

/* The look: a dark panel, an amber for the title bar and what is chosen,
 * a sky blue for the rule and the bars of sliders. */
#define COL_PANEL    14, 18, 30, 238
#define COL_EDGE     70, 82, 110, 255
#define COL_TITLE    232, 150, 40, 255
#define COL_TITLE_TX 22, 20, 28, 255
#define COL_ACCENT   70, 160, 230, 255
#define COL_SEL      36, 56, 90, 255
#define COL_TEXT     206, 212, 224, 255
#define COL_TEXT_HI  255, 255, 255, 255
#define COL_DIM      138, 148, 166, 255
#define COL_OFF      96, 104, 120, 255
#define COL_TRACK    52, 60, 80, 255


static void color(Uint8 r, Uint8 g, Uint8 b, Uint8 a)
{
    SDL_SetRenderDrawColor(painter, r, g, b, a);
}
#define COLOR(c) color(c)

static void text(float col, float row, const char *s)
{
    SDL_RenderDebugText(painter, col * CHAR, row * CHAR, s);
}

static void fill(float col, float row, float w, float h)
{
    SDL_FRect r = { col * CHAR, row * CHAR, w * CHAR, h * CHAR };
    SDL_RenderFillRect(painter, &r);
}

/* The page's frame: the game dimmed behind, the panel, its title bar with
 * the name on the left and the page on the right, and a blue rule. */
static void frame(float x0, float y0, float w, float h, const char *page_name)
{
    SDL_FRect r;

    SDL_SetRenderDrawBlendMode(painter, SDL_BLENDMODE_NONE);
    color(0, 0, 0, 110);
    fill(0, 0, cols, 30);
    COLOR(COL_PANEL);
    fill(x0, y0, w, h);
    COLOR(COL_EDGE);
    r = (SDL_FRect){ x0 * CHAR - 1, y0 * CHAR - 1, w * CHAR + 2, h * CHAR + 2 };
    SDL_RenderRect(painter, &r);
    COLOR(COL_TITLE);
    fill(x0, y0, w, 2.5f);
    COLOR(COL_ACCENT);
    fill(x0, y0 + 2.5f, w, 0.25f);
    COLOR(COL_TITLE_TX);
    text(x0 + 1.5f, y0 + 0.75f, "MAD DASH RECOMP");
    text(x0 + w - 1.5f - (float)strlen(page_name), y0 + 0.75f, page_name);
}

/* Up to two lines of wrapped help, cols wide. */
static void help(float col, float row, int cols, const char *s)
{
    char line[64];
    for (int l = 0; l < 2 && *s; l++) {
        int n = (int)strlen(s), cut = n;
        if (n > cols) {
            cut = cols;
            while (cut > 0 && s[cut] != ' ')
                cut--;
            if (cut == 0)
                cut = cols;
        }
        snprintf(line, sizeof line, "%.*s", cut, s);
        text(col, row + l * 1.25f, line);
        s += cut;
        while (*s == ' ')
            s++;
    }
}

/* A player's device as the Controls page names it. */
static void player_device_name(int player, char *out, size_t n)
{
    mdr_player_dev d;

    if (!mdr_settings_get()->local_multiplayer) {
        snprintf(out, n, "%s", player == 0 ? "all" : "(multiplayer off)");
        return;
    }
    if (!mdr_players_assigned()) {
        snprintf(out, n, "%s", player == 0 ? "keys + 1st pad" : player == 1 ? "2nd pad" :
                               player == 2 ? "3rd pad" : "4th pad");
        return;
    }
    mdr_player_device(player, &d);
    snprintf(out, n, "%s", d.kind == MDR_DEV_NONE ? "none" : d.name);
}

static void draw_controls(void)
{
    const mdr_binding *b = mdr_input_bindings_for(ctl_player);
    const float w = 38, x0 = (cols - w) / 2, y0 = 0.75f, h = 28.5f;

    frame(x0, y0, w, h, "CONTROLS");
    COLOR(COL_DIM);
    text(x0 + 3, ctl_row(CTL_BIND) - 1.25f, "button    key       pad       mouse");
    for (int i = 0; i < CTL_COUNT; i++) {
        float y = ctl_row(i);
        char line[64], dev[40];
        if (i == CTL_PLAYER) {
            player_device_name(ctl_player, dev, sizeof dev);
            snprintf(line, sizeof line, "< Player %d >  %.20s", ctl_player + 1, dev);
        } else if (i < CTL_MOUSE) {
            int bi = i - CTL_BIND;
            const char *k = b[bi].key != SDL_SCANCODE_UNKNOWN ? SDL_GetScancodeName(b[bi].key) : "-";
            snprintf(line, sizeof line, "%-9s %-9.9s %-9.9s %.6s", mdr_input_button_name(bi), k[0] ? k : "?",
                     mdr_input_pad_label(b[bi].pad), mdr_input_mouse_name(b[bi].mouse));
            if (i == selected && capture)
                snprintf(line, sizeof line, "%-9s press a key/button/click", mdr_input_button_name(bi));
        } else if (i == CTL_MOUSE) {
            snprintf(line, sizeof line, "%-9s %s", "Mouse aim", mdr_settings_get()->mouse_aim ? "On" : "Off");
        } else if (i == CTL_MSPEED) {
            snprintf(line, sizeof line, "%-9s %d%%", "Mouse spd", mdr_settings_get()->mouse_speed);
        } else {
            snprintf(line, sizeof line, "%s", i == CTL_RESET ? "Reset to defaults" : "Back");
        }
        if (i == selected) {
            COLOR(COL_SEL);
            fill(x0 + 0.5f, y - 0.0625f, w - 1, 1.125f);
            COLOR(COL_TITLE);
            fill(x0 + 0.5f, y - 0.0625f, 0.25f, 1.125f);
            COLOR(COL_TEXT_HI);
        } else
            COLOR(COL_TEXT);
        text(x0 + 2, y, line);
    }
    COLOR(COL_DIM);
    text(x0 + 1.5f, y0 + h - 2.25f, "A/Enter rebind  Left clear");
    text(x0 + 1.5f, y0 + h - 1.25f, "B/Esc back      Esc frees the mouse");
}

/* Assign players: each player in turn presses a button on their own
 * controller, or a key for the keyboard and mouse. */
static void draw_assign(void)
{
    const float w = 38, h = 13, x0 = (cols - w) / 2, y0 = 8;
    int next = mdr_players_assigning();

    frame(x0, y0, w, h, "PLAYERS");
    for (int p = 0; p < MDR_PLAYERS; p++) {
        char line[64];
        mdr_player_dev d;
        mdr_player_device(p, &d);
        if (p < next)
            snprintf(line, sizeof line, "Player %d  %.26s", p + 1, d.kind == MDR_DEV_NONE ? "none" : d.name);
        else if (p == next)
            snprintf(line, sizeof line, "Player %d  press a button or a key", p + 1);
        else
            snprintf(line, sizeof line, "Player %d  -", p + 1);
        if (p == next)          /* COL_* are four numbers each: no ?: here */
            COLOR(COL_TEXT_HI);
        else
            COLOR(COL_TEXT);
        text(x0 + 2, y0 + 4 + p * 1.25f, line);
    }
    COLOR(COL_DIM);
    text(x0 + 1.5f, y0 + h - 2.25f, "Esc/F1, or a used pad again: done");
    text(x0 + 1.5f, y0 + h - 1.25f, "Players not pressed sit out");
}

/* A line's value as shown, and for a slider its fill (0..1), else -1. */
static float value_of(int item, char *v, size_t n)
{
    const mdr_settings *s = mdr_settings_get();
    static const char *aspects[MDR_ASPECT_COUNT] = { "4:3", "16:9", "21:9" };
    static const char *fits[MDR_FIT_COUNT] = { "Bars", "Stretch", "Zoom" };

    v[0] = 0;
    switch (item) {
    case ITEM_SCALE:  snprintf(v, n, "%gx", s->render_scale2 / 2.0); break;
    case ITEM_MSAA:
        if (s->msaa > 1) snprintf(v, n, "%dx MSAA", s->msaa);
        else snprintf(v, n, "%s", s->fxaa ? "FXAA" : "Off");
        break;
    case ITEM_ANISO:
        if (s->anisotropy > 1) snprintf(v, n, "%dx", s->anisotropy);
        else snprintf(v, n, "Off");
        break;
    case ITEM_ASPECT: snprintf(v, n, "%s", aspects[s->aspect]); break;
    case ITEM_FIT:    snprintf(v, n, "%s", fits[s->fit]); break;
    case ITEM_HUD:    snprintf(v, n, "%s", s->hud_edges ? "Edges" : "Centered"); break;
    case ITEM_SOFT:   snprintf(v, n, "%s", s->soft_filter ? "On" : "Off"); break;
    case ITEM_FPS:    snprintf(v, n, "%s", s->show_fps ? "On" : "Off"); break;
    case ITEM_FULLSCREEN: snprintf(v, n, "%s", s->fullscreen ? "On" : "Off"); break;
    case ITEM_VOLUME:  snprintf(v, n, "%d%%", s->master_volume); return s->master_volume / 100.0f;
    case ITEM_PIC_LOOK:     snprintf(v, n, "%s", s->picture_crt ? "CRT" : "Original"); break;
    case ITEM_PIC_BLOOM: {
        static const char *levels[] = { "Off", "Low", "High" };
        snprintf(v, n, "%s", levels[SDL_clamp(s->bloom, 0, 2)]);
        break;
    }
    case ITEM_PIC_BRIGHT:   snprintf(v, n, "%+d", s->pic_brightness); return (s->pic_brightness + 50) / 100.0f;
    case ITEM_PIC_CONTRAST: snprintf(v, n, "%d%%", s->pic_contrast); return (s->pic_contrast - 50) / 100.0f;
    case ITEM_PIC_GAMMA:    snprintf(v, n, "%d.%02d", s->pic_gamma / 100, s->pic_gamma % 100);
                            return (s->pic_gamma - 50) / 150.0f;
    case ITEM_PIC_SAT:      snprintf(v, n, "%d%%", s->pic_saturation); return s->pic_saturation / 200.0f;
    case ITEM_CHARS:  snprintf(v, n, "%s", s->unlock_characters ? "On" : "Off"); break;
    case ITEM_LEVELS: snprintf(v, n, "%s", s->unlock_levels ? "On" : "Off"); break;
    case ITEM_LOGOS:  snprintf(v, n, "%s", s->skip_logos ? "On" : "Off"); break;
    case ITEM_LAUNCHER: snprintf(v, n, "%s", s->skip_launcher ? "On" : "Off"); break;
    case ITEM_MULTI:  snprintf(v, n, "%s", s->local_multiplayer ? "On" : "Off"); break;
    case ITEM_ASSIGN: snprintf(v, n, "%s", mdr_players_assigned() ? "Set" : "Auto"); break;
    case ITEM_VSYNC:  snprintf(v, n, "%s", s->vsync == MDR_VSYNC_OFF ? "Off" : s->vsync == MDR_VSYNC_FAST ? "Fast" : "On"); break;
    case ITEM_RATE:   snprintf(v, n, "%s", s->fps30 ? "30" : "60"); break;
    case ITEM_ABOUT: {
        const char *ver = SDL_GetAppMetadataProperty(SDL_PROP_APP_METADATA_VERSION_STRING);
        snprintf(v, n, "v%s", ver ? ver : "?");
        break;
    }
    case ITEM_TOUCH:
        snprintf(v, n, "%s", s->touch_buttons == MDR_TOUCH_ALWAYS ? "Always"
                 : s->touch_buttons == MDR_TOUCH_OFF ? "Off" : "Auto");
        break;
    case ITEM_TOUCH_SIZE:  snprintf(v, n, "%d%%", s->touch_size); return (s->touch_size - 90) / 40.0f;
    case ITEM_TOUCH_ALPHA: snprintf(v, n, "%d%%", s->touch_opacity); return (s->touch_opacity - 10) / 90.0f;
    case ITEM_3D: {
        static const char *outs[MDR_AUDIO_COUNT] = { "Stereo", "Mono", "Headphones", "5.1", "7.1" };
        snprintf(v, n, "%s", outs[s->audio_out]);
        break;
    }
    case ITEM_HRTF:   snprintf(v, n, "%s", s->hrtf ? "On" : "Off"); break;
    case ITEM_HEAD:   snprintf(v, n, "%d%%", s->head_size); break;
    case ITEM_NIGHT:  snprintf(v, n, "%s", s->night_mode == 2 ? "High" : s->night_mode == 1 ? "Low" : "Off"); break;
    case ITEM_VSH:    snprintf(v, n, "%s", s->gpu_vertex ? "GPU" : "CPU"); break;
    case ITEM_FVF:    snprintf(v, n, "%s", s->gpu_fixed ? "GPU" : "CPU"); break;
    case ITEM_INTERP: {
        static const char *steps[] = { "Off", "Interp.", "LS 2x", "LS 3x", "LS 4x" };
        snprintf(v, n, "%s", steps[frame_gen_step(s)]);
        break;
    }
    case ITEM_LSMODE: snprintf(v, n, "%s", s->lsfg_performance ? "Performance" : "Quality"); break;
    case ITEM_LSDLL: {
#ifdef MDR_HAVE_LSFG
        char found[MDR_PATH_MAX];
        if (s->lsfg_dll[0]) {
            const char *f = s->lsfg_dll + strlen(s->lsfg_dll);
            while (f > s->lsfg_dll && f[-1] != '/' && f[-1] != '\\')
                f--;
            snprintf(v, n, "%.14s", f);
        } else {
            snprintf(v, n, "%s", mdr_lsfg_find_dll(mdr_data_dir(), found, sizeof found) ? "Found" : "Missing");
        }
#else
        snprintf(v, n, "Not built");
#endif
        break;
    }
    case ITEM_GPU:    snprintf(v, n, "Vulkan"); break;
    case ITEM_GPUDRV: snprintf(v, n, "%.14s", s->gpu_driver[0] ? s->gpu_driver : "System"); break;
    case ITEM_PICK: {   /* the end of the path: the file or folder's name */
        const char *f = launcher_files ? launcher_files : "-";
        size_t len = strlen(f);
        snprintf(v, n, "%s%s", len > 16 ? ".." : "", len > 16 ? f + len - 14 : f);
        break;
    }
    case ITEM_GO_DISPLAY: case ITEM_GO_PICTURE: case ITEM_GO_SOUND: case ITEM_GO_GAMEPLAY:
    case ITEM_GO_ADVANCED: case ITEM_GO_TOUCH: case ITEM_GO_CHEATS: case ITEM_CONTROLS:
        snprintf(v, n, ">"); break;
    }
    return -1.0f;
}

static const char *label_of(int item)
{
    switch (item) {
    case ITEM_SCALE:  return "Resolution";
    case ITEM_MSAA:   return "Anti-aliasing";
    case ITEM_ANISO:  return "Texture filter";
    case ITEM_ASPECT: return "Aspect ratio";
    case ITEM_FIT:    return "Fit to window";
    case ITEM_HUD:    return "HUD";
    case ITEM_SOFT:   return "TV softening";
    case ITEM_FPS:    return "Show FPS";
    case ITEM_FULLSCREEN: return "Fullscreen";
    case ITEM_VOLUME:  return "Master";
    case ITEM_PIC_LOOK:     return "Look";
    case ITEM_PIC_BLOOM:    return "Bloom";
    case ITEM_PIC_BRIGHT:   return "Brightness";
    case ITEM_PIC_CONTRAST: return "Contrast";
    case ITEM_PIC_GAMMA:    return "Gamma";
    case ITEM_PIC_SAT:      return "Saturation";
    case ITEM_PIC_RESET:    return "Reset picture";
    case ITEM_CHARS:  return "Unlock characters";
    case ITEM_LEVELS: return "Unlock levels";
    case ITEM_LOGOS:  return "Skip logos";
    case ITEM_LAUNCHER: return "Skip launcher";
    case ITEM_MULTI:  return "Local multiplayer";
    case ITEM_ASSIGN: return "Assign players";
    case ITEM_VSYNC:  return "VSync";
    case ITEM_RATE:   return "Frame rate";
    case ITEM_TOUCH:  return "Touch buttons";
    case ITEM_ABOUT:  return "About";
    case ITEM_TOUCH_SIZE: return "Touch size";
    case ITEM_TOUCH_ALPHA: return "Touch opacity";
    case ITEM_3D:     return "Output";
    case ITEM_HRTF:   return "3D sound";
    case ITEM_HEAD:   return "Head size";
    case ITEM_NIGHT:  return "Night mode";
    case ITEM_VSH:    return "Vertex programs";
    case ITEM_FVF:    return "Fixed function";
    case ITEM_INTERP: return "Frame gen.";
    case ITEM_LSMODE: return "LS mode";
    case ITEM_LSDLL:  return "Lossless.dll";
    case ITEM_GPU:    return "Graphics";
    case ITEM_GPUDRV: return "GPU driver";
    case ITEM_START:  return launcher_files_ok ? "Start game" : "Start game (no files)";
    case ITEM_PICK:   return "Game files";
    case ITEM_EXIT:   return "Exit";
    case ITEM_CLOSE:  return "Close";
    case ITEM_QUIT:   return quit_armed ? "Quit? Press again" : "Quit game";
    case ITEM_BACK:   return "Back";
    case ITEM_CONTROLS:    return "Controls";
    case ITEM_GO_DISPLAY:  return "Display";
    case ITEM_GO_PICTURE:  return "Picture";
    case ITEM_GO_SOUND:    return "Sound";
    case ITEM_GO_GAMEPLAY: return "Gameplay";
    case ITEM_GO_ADVANCED: return "Advanced";
    case ITEM_GO_TOUCH:    return "Touch controls";
    case ITEM_GO_CHEATS:   return "Cheats";
    }
    return "";
}

/* One line of help for the chosen setting: at most 31 characters, the
 * panel's width. */
static const char *help_of(int item)
{
    switch (item) {
    case ITEM_SCALE:  return "Multiples of 640x480.";
    case ITEM_MSAA:   return "Smoother edges. MSAA is best.";
    case ITEM_ANISO:  return "Anisotropic: sharper far away.";
    case ITEM_ASPECT:
        return mdr_widescreen_needs_restart() ? "Takes effect at the next race." : "Wider shows more to the sides.";
    case ITEM_FIT:    return "Bars, stretched or zoomed.";
    case ITEM_HUD:    return "Wide: race gauge in the corner.";
    case ITEM_SOFT:   return "A slight TV-like blur.";
    case ITEM_FPS:    return "Frames per second, top left.";
    case ITEM_FULLSCREEN: return "Fullscreen or a window.";
    case ITEM_VOLUME:  return "Everything the game plays.";
    case ITEM_PIC_LOOK:     return "CRT: richer, like an old TV.";
    case ITEM_PIC_BLOOM:    return "A glow around bright lights.";
    case ITEM_PIC_BRIGHT:   return "Lighter or darker overall.";
    case ITEM_PIC_CONTRAST: return "Darks darker, lights lighter.";
    case ITEM_PIC_GAMMA:    return "Above 1 lifts the midtones.";
    case ITEM_PIC_SAT:      return "How strong the colors are.";
    case ITEM_PIC_RESET:    return "Back to the game's own picture.";
    case ITEM_CHARS:  return "All 15 in versus. Save kept.";
    case ITEM_LEVELS: return "Every level to choose. Save kept.";
    case ITEM_LOGOS:  return "Skips the Eidos and Crystal Dynamics logos at boot.";
    case ITEM_LAUNCHER: return "Start at once. Shift: launcher.";
    case ITEM_MULTI:  return "Off: every pad plays player 1.";
    case ITEM_ASSIGN: return "Each player presses. Left: auto.";
    case ITEM_VSYNC:  return "Fast/Off: more fps. Off tears.";
    case ITEM_RATE:   return "60 is default.";
    case ITEM_TOUCH:  return "Auto hides them while a controller is connected.";
    case ITEM_ABOUT:  return "Mad Dash Recomp by wootbeer github.com/wootbeer";
    case ITEM_TOUCH_SIZE: return "Size of the on-screen controls.";
    case ITEM_TOUCH_ALPHA: return "Opacity of the on-screen controls.";
    case ITEM_3D: {
        static const char *helps[MDR_AUDIO_COUNT] = { "Two speakers or a TV.", "One speaker: both sides as one.",
                                                      "Headphones: sounds around you.",
                                                      "5.1 speakers: sound all around.",
                                                      "7.1 speakers: the sides too." };
        return helps[mdr_settings_get()->audio_out];
    }
    case ITEM_HRTF:
        if (mdr_settings_get()->hrtf)
            return "3D Filter";
        return mdr_settings_get()->audio_out >= MDR_AUDIO_SURROUND ? "Panned around the speakers." : "A plain left/right pan.";
    case ITEM_HEAD:   return "Fits 3D sound to your head. 100% is the Xbox's.";
    case ITEM_NIGHT:  return "Quiet sounds louder, loud ones softer.";
    case ITEM_VSH:    return "GPU is faster.";
    case ITEM_FVF:    return "GPU is faster.";
    case ITEM_INTERP: {
        const mdr_settings *s = mdr_settings_get();
        bool ls = s->lsfg_multiplier >= 2;
        if (launcher)
            return ls ? "LS: Lossless Scaling's frames." : "Interp.: our own blending.";
#ifdef MDR_HAVE_LSFG
        if (ls && !mdr_gfx_lsfg_active() && mdr_lsfg_status()[0])
            return "Can't run here: see the log.";
#else
        if (ls)
            return "This build has no LS: BUILDING.";
#endif
        if (ls != mdr_gfx_lsfg_active())
            return "Takes effect at the next start.";
        return ls ? "60 fps x this; needs that Hz." : "Smooth motion above 60 fps.";
    }
    case ITEM_LSMODE: return "Performance: lighter, rougher.";
#ifdef MDR_HAVE_LSFG
    case ITEM_LSDLL:  return "OK: choose; Left: look for it.";
#else
    case ITEM_LSDLL:  return "This build has no LS: BUILDING.";
#endif
    case ITEM_GPU:    return "The graphics API.";
    case ITEM_GPUDRV:
        return driver_note == DRIVER_BAD ? "Not a driver: see the log."
             : driver_note == DRIVER_NEW ? "Set: from the next start."
             : driver_note == DRIVER_SYSTEM ? "Phone's own: from next start."
             : "OK: a Turnip zip. Left: phone's.";
    case ITEM_START:  return launcher_files_ok ? "Play." : "Choose your game files first.";
#ifdef __ANDROID__
    case ITEM_PICK:   return "Your disc image.";
#else
    case ITEM_PICK:   return "A disc image or a folder.";
#endif
    case ITEM_EXIT:   return "Quit.";
    case ITEM_CLOSE:  return "Back to the game.";
    case ITEM_QUIT:   return "Unsaved progress is lost.";
    case ITEM_BACK:   return "Back to the main list.";
    case ITEM_CONTROLS:    return "Keys, pad and mouse.";
    case ITEM_GO_DISPLAY:  return "Resolution, aspect, window.";
    case ITEM_GO_PICTURE:  return "CRT look, brightness, color.";
    case ITEM_GO_SOUND:    return "Volume, stereo or 5.1.";
    case ITEM_GO_GAMEPLAY: return "Logos, launcher, players.";
    case ITEM_GO_ADVANCED: return "Frame generation and more.";
    case ITEM_GO_TOUCH:    return "On-screen buttons: when, size.";
    case ITEM_GO_CHEATS:   return "Unlock characters and levels.";
    }
    return "";
}


static void draw_menu(void)
{
    int n;
    const int *items = page_items(&n);
    /* rows two cells apart, closer on long pages so the panel (its title,
     * rows and help line) stays inside the layer's 30 with 0.75 to spare
     * above and below: at 0.5 the longest pages' bottom edge, a pixel
     * outside the panel, fell off the layer */
    const float w = 34, x0 = (cols - w) / 2, step = SDL_min(2.0f, 18.5f / (float)n);
    const float h = 4.0f + n * step + 6.0f, y0 = SDL_max((30 - h) / 2, 0.75f);
    char v[40];

    frame(x0, y0, w, h, page_names[page]);
    menu_x0 = x0;
    menu_y0 = y0;
    menu_w = w;
    menu_h = h;
    menu_step = step;
    for (int i = 0; i < n; i++) {
        int item = items[i];
        float y = y0 + 4.0f + i * step;
        float fillv = value_of(item, v, sizeof v);
        bool sel = i == selected, off = (item == ITEM_START && !launcher_files_ok) || item_inactive(item);

        if (item == ITEM_BACK || item == ITEM_CLOSE || item == ITEM_EXIT) {
            COLOR(COL_TRACK);       /* a rule before the way out, in the gap above it */
            fill(x0 + 1, y - SDL_min(0.6f, (step - 1.0f) * 0.5f + 0.0625f), w - 2, 0.125f);
        }
        if (sel) {
            COLOR(COL_SEL);
            fill(x0 + 0.5f, y - 0.4f, w - 1, SDL_min(1.8f, step));
            COLOR(COL_TITLE);
            fill(x0 + 0.5f, y - 0.4f, 0.3f, SDL_min(1.8f, step));
        }
        if (off)
            COLOR(COL_OFF);
        else if (sel)
            COLOR(COL_TEXT_HI);
        else
            COLOR(COL_TEXT);
        text(x0 + 2, y, label_of(item));
        if (fillv >= 0.0f) {        /* a slider, its value after it */
            float bx = x0 + w - 16, bw = 9;
            COLOR(COL_TRACK);
            fill(bx, y + 0.25f, bw, 0.5f);
            if (sel)
                COLOR(COL_TITLE);
            else
                COLOR(COL_ACCENT);
            fill(bx, y + 0.25f, bw * SDL_clamp(fillv, 0.0f, 1.0f), 0.5f);
            color(sel ? 255 : 206, sel ? 255 : 212, sel ? 255 : 224, 255);
            text(x0 + w - 1.5f - (float)strlen(v), y, v);
        } else if (v[0]) {
            float vx = x0 + w - 1.5f - (float)strlen(v);
            if (off)
                COLOR(COL_OFF);
            else if (sel && !is_link(item)) {     /* < value > on what Left/Right change */
                vx -= 2;
                COLOR(COL_TITLE);
                text(vx - 2, y, "<");
                text(x0 + w - 2.5f, y, ">");
                COLOR(COL_TEXT_HI);
            } else if (is_link(item))
                color(sel ? 232 : 138, sel ? 150 : 148, sel ? 40 : 166, 255);
            text(vx, y, v);
        }
    }
    /* help for the chosen line, then the keys */
    COLOR(COL_TRACK);
    fill(x0 + 1, y0 + h - 5.5f, w - 2, 0.125f);
    COLOR(COL_DIM);
    help(x0 + 1.5f, y0 + h - 4.75f, (int)w - 3, help_of(items[selected < n ? selected : 0]));
    COLOR(COL_OFF);
    text(x0 + 1.5f, y0 + h - 1.5f, page != PAGE_MAIN ? "A select   </> change   B back"
                                   : launcher ? "A select   </> change" : "A select   </> change   B close");
}

void mdr_overlay_save_bmp(const char *path)
{
    if (image && !SDL_SaveBMP(image, path))
        SDL_Log("overlay: cannot save %s: %s", path, SDL_GetError());
}

SDL_Surface *mdr_overlay_image(bool *changed)
{
    take_picked_dll();      /* the launcher draws the menu but counts no game frames */
    *changed = false;
    if (!mdr_overlay_visible())
        return NULL;
    if (!image) {
        image = SDL_CreateSurface(MDR_OVERLAY_W, MDR_OVERLAY_H, SDL_PIXELFORMAT_RGBA32);
        painter = image ? SDL_CreateSoftwareRenderer(image) : NULL;
        if (!painter) {
            SDL_Log("overlay: cannot draw (%s)", SDL_GetError());
            return NULL;
        }
        SDL_SetRenderDrawBlendMode(painter, SDL_BLENDMODE_NONE);
        dirty = true;
    }
    {   /* The layer is shown with the game's frame: in its widescreen mode
         * that is stretched to 16:9 or wider, so draw narrower by as much to
         * come out right (the FPS box and the menu were widened over the
         * picture). */
        static float squeeze = -1.0f;
        float sq = (4.0f / 3.0f) / mdr_widescreen_ratio();
        if (sq != squeeze) {
            squeeze = sq;
            SDL_SetRenderScale(painter, SCALE * sq, SCALE);
            cols = MDR_OVERLAY_W / (SCALE * sq * CHAR);
            cell_w = SCALE * sq * CHAR;
            cell_h = SCALE * CHAR;
            dirty = true;
        }
    }
    if (!dirty)
        return image;
    SDL_SetRenderDrawColor(painter, 0, 0, 0, 0);
    SDL_RenderClear(painter);
    if (open_ && mdr_players_assigning() >= 0)
        draw_assign();
    else if (open_ && controls)
        draw_controls();
    else if (open_)
        draw_menu();
    if (mdr_settings_get()->show_fps || (building && !open_)) {
        /* Smaller than the menu's text (they sit over the game): drawn at
         * SMALL of its size, so in these units the layer is wider. */
        float sq = (4.0f / 3.0f) / mdr_widescreen_ratio();
        float wide = cols / SMALL;              /* the layer's width in small characters */
        SDL_SetRenderScale(painter, SCALE * SMALL * sq, SCALE * SMALL);
        if (mdr_settings_get()->show_fps) {
            char buf[32];
            SDL_FRect bg = { 0, 0, 8 * CHAR, 1.75f * CHAR };
            snprintf(buf, sizeof buf, fps < 0 ? "-- fps" : "%d fps", fps);
            SDL_SetRenderDrawColor(painter, 0, 0, 0, 140);
            SDL_RenderFillRect(painter, &bg);
            SDL_SetRenderDrawColor(painter, 255, 255, 0, 255);
            text(0.4f, 0.4f, buf);
        }
        if (building && !open_) {
            static const char note[] = "Building shaders";
            float n = (float)(sizeof note - 1);
            float rows = 30.0f / SMALL;
            SDL_FRect bg = { (wide - n - 0.8f) * CHAR, (rows - 1.75f) * CHAR, (n + 0.8f) * CHAR, 1.75f * CHAR };
            SDL_SetRenderDrawColor(painter, 0, 0, 0, 110);
            SDL_RenderFillRect(painter, &bg);
            SDL_SetRenderDrawColor(painter, 200, 200, 200, 200);
            text(wide - n - 0.4f, rows - 1.35f, note);
        }
        SDL_SetRenderScale(painter, SCALE * sq, SCALE);
    }
    SDL_FlushRenderer(painter);
    dirty = false;
    *changed = true;
    return image;
}
