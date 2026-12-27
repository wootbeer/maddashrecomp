/*
 * Controller input, replaced at the XAPI level.
 *
 * The title links XAPI's XPP input stack, which talks to the Xbox's USB host
 * controller. There is none, so no controller ever appears. Its entry points
 * the game calls are replaced here and fed from SDL3: gamepads, plus keyboard
 * and mouse on port 0.
 *
 * From Orta Recomp's, re-addressed for Mad Dash's XAPI 3911 (XbSymbolDatabase
 * names; each `ret N` the same as 4928's). Conventions as in dsound_hle.c:
 * __stdcall, argument n at g_esp + 4 + 4n, each pops what the original's
 * `ret N` did (measured from the binary).
 *
 * Ports: port 0 is always connected (keyboard and mouse, and the first
 * gamepad); further gamepads take ports 1-3 in the order SDL reports them.
 *
 * Keyboard (port 0):
 *   WASD left stick     IJKL right stick     arrows d-pad
 *   Space A   Left Shift B   F X   R Y   Z White   C Black
 *   Q left trigger   E right trigger   Enter Start   Tab Back
 *   left mouse button A (so a click skips a logo)
 * Gamepad: Xbox layout by position; LB is White, RB is Black.
 */

#include "recomp_types.h"
#include "input_map.h"
#include "config.h"

#include "guest/guest.h"
#include "xbox_memory_layout.h"
#include "gfx/overlay.h"
#ifdef __ANDROID__
#include "android/touch_controls.h"
#endif

#include <SDL3/SDL.h>
#include <stdlib.h>
#include <string.h>

#define ARG(n)      MEM32(g_esp + 4 + 4 * (n))
#define RETURN(argbytes, v) do { g_eax = (uint32_t)(v); g_esp += 4 + (argbytes); return; } while (0)

/* XDEVICE_TYPE_GAMEPAD: the address of XAPI's gamepad device-type table in
 * this XBE. Every XGetDevices/XInputOpen for a controller passes it; other
 * types (memory units, voice) get no devices. The table's port masks are
 * kept current (XGetDeviceChanges reads them, unhooked):
 * +0 connected now, +4 changed since the last XGetDevices, +8 connected at
 * the last XGetDevices. */
#define TYPE_GAMEPAD 0x0028D800u     /* XAPILIB g_DeviceType_Gamepad (XbSymbolDatabase) */
#define TYPE_CURRENT  0
#define TYPE_CHANGED  4
#define TYPE_PREVIOUS 8

/* Controllers appear this long after XInitDevices, as a hot-plug insertion,
 * the way USB enumeration makes them appear on the console. The game picks
 * its player's controller from an insertion; one present from the very first
 * query is never taken up. */
#define ENUMERATION_MS 1000

#define PORTS 4

/* The handle XInputOpen returns is XPP's device record. Orta reached it only
 * through these entry points (Mad Dash likewise, as far as known), but it
 * is guest memory laid out like the real one all the same (4928's):
 *   +0x00 device object (its +0x04 bit 1: removed, in XDK 4928)
 *   +0x08 packet number   +0x14 last input report (id, length, XINPUT_GAMEPAD) */
#define REC_DEVICE   0x00
#define REC_PACKET   0x08
#define REC_REPORT   0x14
#define REC_SIZE     0xC0
#define DEV_FLAGS    0x04
#define DEV_REMOVED  0x02
#define DEV_SIZE     0x20

#define ERROR_SUCCESS            0u
#define ERROR_DEVICE_NOT_CONNECTED 1167u
#define ERROR_IO_PENDING         997u

/* XINPUT_GAMEPAD.wButtons */
#define XB_DPAD_UP    0x0001
#define XB_DPAD_DOWN  0x0002
#define XB_DPAD_LEFT  0x0004
#define XB_DPAD_RIGHT 0x0008
#define XB_START      0x0010
#define XB_BACK       0x0020
#define XB_LTHUMB     0x0040
#define XB_RTHUMB     0x0080

/* XINPUT_GAMEPAD.bAnalogButtons[] */
enum { AB_A, AB_B, AB_X, AB_Y, AB_BLACK, AB_WHITE, AB_LTRIG, AB_RTRIG };

typedef struct pad_state {
    uint16_t buttons;
    uint8_t  analog[8];
    int16_t  thumb[4];      /* LX, LY, RX, RY; up is positive, as on Xbox */
} pad_state;

#define MAX_PADS 8
static SDL_Gamepad *pads[MAX_PADS];  /* every open controller, in the order they came */
/* Each port's controllers and whether it has the keyboard and mouse
 * (route_ports, on the game thread). */
static SDL_Gamepad *port_pads[PORTS][MAX_PADS];
static int port_npads[PORTS];
static int kb_port;                 /* -1: the keyboard plays nobody */
static uint32_t packet[PORTS];
static pad_state last[PORTS];
static uint32_t records[PORTS];     /* guest VA of each port's device record */
static uint64_t init_ms;            /* when the game called XInitDevices */
static bool ready;

/* ── SDL side ───────────────────────────────────────────────────────── */

static void input_init(void)
{
    if (ready)
        return;
    ready = true;
    if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD))
        SDL_Log("input: gamepads unavailable: %s", SDL_GetError());
    mdr_input_watch_taps();
}

/* Which controllers and whether the keyboard play each port:
 *   Local multiplayer off: the keyboard and every controller, player 1.
 *   On, players not assigned: the keyboard and the first controller
 *     player 1, the next ones players 2-4. One that goes leaves its player
 *     without: the others keep theirs, and the next to come takes its place
 *     (refresh_pads puts it there).
 *   On and assigned (the menu's Assign players): each player's device; a
 *     controller from an earlier run, or plugged in again, is found by its
 *     kind (GUID), the first one no other player has. */
static void route_ports(void)
{
    bool used[MAX_PADS] = { false };

    SDL_zeroa(port_npads);
    kb_port = 0;
    if (!mdr_settings_get()->local_multiplayer) {
        for (int i = 0; i < MAX_PADS; i++)
            if (pads[i])
                port_pads[0][port_npads[0]++] = pads[i];
        return;
    }
    if (!mdr_players_assigned()) {
        for (int i = 0; i < PORTS; i++)
            if (pads[i]) {
                port_pads[i][0] = pads[i];
                port_npads[i] = 1;
            }
        return;
    }
    kb_port = -1;
    /* every player's controller of this run first, then ones of the same kind */
    for (int pass = 0; pass < 2; pass++)
        for (int p = 0; p < PORTS; p++) {
            mdr_player_dev d;
            mdr_player_device(p, &d);
            if (d.kind == MDR_DEV_KEYBOARD && kb_port < 0)
                kb_port = p;
            if (d.kind != MDR_DEV_PAD)
                continue;
            for (int i = 0; i < MAX_PADS && !port_npads[p]; i++) {
                SDL_JoystickID id = pads[i] ? SDL_GetGamepadID(pads[i]) : 0;
                char guid[33];
                if (!id || used[i])
                    continue;
                if (pass == 0 && id != d.id)
                    continue;
                SDL_GUIDToString(SDL_GetGamepadGUIDForID(id), guid, sizeof guid);
                if (pass == 1 && strcmp(guid, d.guid) != 0)
                    continue;
                if (pass == 1)
                    mdr_player_found(p, d.id, id);
                used[i] = true;
                port_pads[p][0] = pads[i];
                port_npads[p] = 1;
            }
        }
}

/* Open gamepads that appeared, forget ones that went away, and give each
 * port its devices. */
static void refresh_pads(void)
{
    SDL_JoystickID *ids;
    int count = 0;

    input_init();
    for (int i = 0; i < MAX_PADS; i++)
        if (pads[i] && !SDL_GamepadConnected(pads[i])) {
            SDL_CloseGamepad(pads[i]);
            pads[i] = NULL;
        }
    ids = SDL_GetGamepads(&count);
    for (int i = 0; ids && i < count; i++) {
        bool open = false;
        for (int p = 0; p < MAX_PADS; p++)
            if (pads[p] && SDL_GetGamepadID(pads[p]) == ids[i])
                open = true;
        for (int p = 0; !open && p < MAX_PADS; p++)
            if (!pads[p]) {
                pads[p] = SDL_OpenGamepad(ids[i]);
                if (pads[p])
                    SDL_Log("input: %s connected", SDL_GetGamepadName(pads[p]));
                open = true;
            }
    }
    SDL_free(ids);
    route_ports();
}

/* MDR_INPUT_SCRIPT (below): ports 2-4 it presses on count as connected. */
static void load_script(void);
static int script_len;
static uint32_t script_ports;
static bool script_keys;        /* it has menu keys */

static uint32_t connected_mask(void)
{
    uint32_t mask;

    if (script_len < 0)
        load_script();
    mask = 1u | script_ports;     /* port 0 always: the game's player 1 */
    for (int p = 1; p < PORTS; p++)
        if (port_npads[p] || kb_port == p)
            mask |= 1u << p;
    return mask;
}

/* MDR_INPUT_SCRIPT: scripted presses on port 1 for headless testing, as
 * "frame:button:frames,..." (frames counted from the first presented frame;
 * buttons a b x y black white lt rt start back up down left right). E.g.
 * "2700:start:6,2760:a:6" presses Start, then A a second later. A port
 * number before the button presses it on that port, which then counts as
 * connected: "6000:2a:6" is player 2's A. Menu keys go to the window as
 * key events, for the options menu: kf1 kup kdown kleft kright kenter kesc,
 * timed in milliseconds from the first frame shown ("3000:kf1:50"). */
#define SCRIPT_MAX 32
static struct { uint64_t at, len; int port; char button[8]; bool down, up; } script[SCRIPT_MAX];
static int script_len = -1;

uint64_t mdr_gfx_frame_count(void);

static void load_script(void)
{
    const char *v = SDL_getenv("MDR_INPUT_SCRIPT");
    script_len = 0;
    while (v && *v && script_len < SCRIPT_MAX) {
        unsigned long long at, len;
        char button[8];
        int port = 0;
        if (SDL_sscanf(v, "%llu:%7[a-z0-9]:%llu", &at, button, &len) != 3)
            break;
        if (button[0] == 'k')
            script_keys = true;
        if (button[0] >= '1' && button[0] <= '4') {
            port = button[0] - '1';
            SDL_memmove(button, button + 1, sizeof button - 1);
            if (port)
                script_ports |= 1u << port;
        }
        script[script_len].at = at;
        script[script_len].len = len;
        script[script_len].port = port;
        SDL_strlcpy(script[script_len].button, button, sizeof button);
        script_len++;
        v = SDL_strchr(v, ',');
        if (v) v++;
    }
    if (script_len)
        SDL_Log("input: %d scripted presses", script_len);
}

static void apply_script(int port, pad_state *s)
{
    static const struct { const char *name; uint16_t bit; int ab; } names[] = {
        { "a", 0, AB_A }, { "b", 0, AB_B }, { "x", 0, AB_X }, { "y", 0, AB_Y },
        { "black", 0, AB_BLACK }, { "white", 0, AB_WHITE },
        { "lt", 0, AB_LTRIG }, { "rt", 0, AB_RTRIG },
        { "start", XB_START, -1 }, { "back", XB_BACK, -1 },
        { "up", XB_DPAD_UP, -1 }, { "down", XB_DPAD_DOWN, -1 },
        { "left", XB_DPAD_LEFT, -1 }, { "right", XB_DPAD_RIGHT, -1 },
    };
    uint64_t now;

    if (script_len < 0)
        load_script();
    if (!script_len)
        return;
    now = mdr_gfx_frame_count();
    for (int i = 0; i < script_len; i++) {
        if (script[i].port != port || now < script[i].at || now >= script[i].at + script[i].len)
            continue;
        for (size_t j = 0; j < SDL_arraysize(names); j++)
            if (SDL_strcmp(names[j].name, script[i].button) == 0) {
                s->buttons |= names[j].bit;
                if (names[j].ab >= 0)
                    s->analog[names[j].ab] = 255;
            }
        /* The left stick, full over: lsl, lsr, lsu, lsd. */
        if (SDL_strncmp(script[i].button, "ls", 2) == 0) {
            char d = script[i].button[2];
            if (d == 'l') s->thumb[0] = -32767;
            if (d == 'r') s->thumb[0] = 32767;
            if (d == 'u') s->thumb[1] = 32767;
            if (d == 'd') s->thumb[1] = -32767;
        }
    }
}

/* Skip logos: while the Eidos and Crystal Dynamics logos play
 * (src/guest/logos.c), the first controller presses A for 4 frames in
 * every 8, the press that skips a logo on the console (the game looks for
 * a new press). Up to 20 s at most. */
static void skip_logos(pad_state *s)
{
    static uint64_t since;
    uint64_t now = mdr_gfx_frame_count();

    if (!mdr_settings_get()->skip_logos || !mdr_guest_logos_playing()) {
        since = 0;
        return;
    }
    if (!since)
        since = now;
    if (now - since < 20 * 60 && (now / 4) % 2 == 0)
        s->analog[AB_A] = 255;
}

/* The script's menu keys (k...), timed in milliseconds from the script's
 * start: the menu holds the game, and its frames, while it is open. Main
 * thread, once a shown frame (renderer.c). With MDR_SCREENSHOT, the menu's
 * image is saved there 300 ms after each key (menu_<ms>.bmp). */
void mdr_input_script_keys(void)
{
    static Uint64 t0, shot_at;
    Uint64 ms;

    if (script_len <= 0 || !script_keys)
        return;
    if (!t0)
        t0 = SDL_GetTicks();
    ms = SDL_GetTicks() - t0;
    if (shot_at && ms >= shot_at) {
        const char *dir = SDL_getenv("MDR_SCREENSHOT");
        char path[1024];
        shot_at = 0;
        if (dir) {
            SDL_snprintf(path, sizeof path, "%s/menu_%06llu.bmp", dir, (unsigned long long)ms);
            mdr_overlay_save_bmp(path);
        }
    }
    for (int i = 0; i < script_len; i++) {
        static const struct { const char *name; SDL_Keycode key; SDL_Scancode sc; } keys[] = {
            { "kf1", SDLK_F1, SDL_SCANCODE_F1 }, { "kup", SDLK_UP, SDL_SCANCODE_UP },
            { "kdown", SDLK_DOWN, SDL_SCANCODE_DOWN }, { "kleft", SDLK_LEFT, SDL_SCANCODE_LEFT },
            { "kright", SDLK_RIGHT, SDL_SCANCODE_RIGHT }, { "kenter", SDLK_RETURN, SDL_SCANCODE_RETURN },
            { "kesc", SDLK_ESCAPE, SDL_SCANCODE_ESCAPE },
        };
        for (size_t j = 0; j < SDL_arraysize(keys); j++) {
            SDL_Event ev;
            bool down = !script[i].down && ms >= script[i].at;
            bool up = script[i].down && !script[i].up && ms >= script[i].at + script[i].len;
            if (SDL_strcmp(keys[j].name, script[i].button) != 0 || (!down && !up))
                continue;
            SDL_zero(ev);
            ev.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
            ev.key.key = keys[j].key;
            ev.key.scancode = keys[j].sc;
            ev.key.down = down;
            SDL_PushEvent(&ev);
            if (down)
                script[i].down = true;
            else {
                script[i].up = true;
                shot_at = ms + 300;
            }
        }
    }
}

static int16_t axis_from_keys(const bool *k, SDL_Scancode neg, SDL_Scancode pos)
{
    return (int16_t)((k[pos] ? 32767 : 0) - (k[neg] ? 32767 : 0));
}

static int16_t clamp16(int v)
{
    return (int16_t)(v < -32768 ? -32768 : v > 32767 ? 32767 : v);
}

/* The stick of the controllers on a port that is pushed furthest. */
static int16_t port_axis(int port, SDL_GamepadAxis axis, bool flip)
{
    int best = 0;
    for (int i = 0; i < port_npads[port]; i++) {
        int v = SDL_GetGamepadAxis(port_pads[port][i], axis);
        if (flip)
            v = -v;
        if (abs(v) > abs(best))
            best = v;
    }
    return clamp16(best);
}

static void read_port(int port, pad_state *s)
{
    const bool kb = port == kb_port;

    memset(s, 0, sizeof *s);
    {   /* The Xbox buttons, from their bindings (input_map.c): the
         * controller on every port, the keyboard on the first. */
        static const struct { uint16_t bit; int ab; } xb[MDR_IN_COUNT] = {
            [MDR_IN_A] = { 0, AB_A }, [MDR_IN_B] = { 0, AB_B }, [MDR_IN_X] = { 0, AB_X },
            [MDR_IN_Y] = { 0, AB_Y }, [MDR_IN_BLACK] = { 0, AB_BLACK }, [MDR_IN_WHITE] = { 0, AB_WHITE },
            [MDR_IN_LTRIG] = { 0, AB_LTRIG }, [MDR_IN_RTRIG] = { 0, AB_RTRIG },
            [MDR_IN_START] = { XB_START, -1 }, [MDR_IN_BACK] = { XB_BACK, -1 },
            [MDR_IN_UP] = { XB_DPAD_UP, -1 }, [MDR_IN_DOWN] = { XB_DPAD_DOWN, -1 },
            [MDR_IN_LEFT] = { XB_DPAD_LEFT, -1 }, [MDR_IN_RIGHT] = { XB_DPAD_RIGHT, -1 },
            [MDR_IN_LTHUMB] = { XB_LTHUMB, -1 }, [MDR_IN_RTHUMB] = { XB_RTHUMB, -1 },
        };
        const mdr_binding *bind = mdr_input_bindings_for(port);
        const bool *k = kb ? SDL_GetKeyboardState(NULL) : NULL;
        /* With Alt held, Enter is the fullscreen toggle (renderer.c), not a button. */
        bool alt = (SDL_GetModState() & SDL_KMOD_ALT) != 0;
        SDL_MouseButtonFlags mb = k ? mdr_mouse_buttons() : 0;
        /* Pressed and let go since the last read (input_map.h): pressed for
         * this one. The game finds its presses by comparing two reads (one
         * for each pad an update, 0x000D42C0). */
        bool key_taps[SDL_SCANCODE_COUNT] = { false };
        SDL_MouseButtonFlags mouse_taps = 0;
        Uint32 pad_taps[MAX_PADS];
        if (kb)
            mdr_input_take_kb_taps(key_taps, &mouse_taps);
        for (int j = 0; j < port_npads[port]; j++)
            pad_taps[j] = mdr_input_take_pad_taps(port_pads[port][j]);
        mb |= mouse_taps;
        for (int i = 0; i < MDR_IN_COUNT; i++) {
            int level = 0;
            for (int j = 0; j < port_npads[port]; j++) {
                level = SDL_max(level, mdr_input_pad_level(port_pads[port][j], bind[i].pad));
                if (bind[i].pad >= 0 && bind[i].pad < SDL_GAMEPAD_BUTTON_COUNT && (pad_taps[j] >> bind[i].pad & 1))
                    level = 255;
            }
            if (bind[i].mouse && (mb & SDL_BUTTON_MASK(bind[i].mouse)))
                level = 255;
            if (k && bind[i].key != SDL_SCANCODE_UNKNOWN && k[bind[i].key] &&
                !(alt && bind[i].key == SDL_SCANCODE_RETURN))
                level = 255;
            if (bind[i].key != SDL_SCANCODE_UNKNOWN && key_taps[bind[i].key])
                level = 255;
            if (xb[i].ab >= 0) {
                if (level > s->analog[xb[i].ab])
                    s->analog[xb[i].ab] = (uint8_t)level;
            } else if (level > 128) {
                s->buttons |= xb[i].bit;
            }
        }
    }
    /* SDL's Y axes grow downward, Xbox's upward (clamped: -(-32768)). */
    s->thumb[0] = port_axis(port, SDL_GAMEPAD_AXIS_LEFTX, false);
    s->thumb[1] = port_axis(port, SDL_GAMEPAD_AXIS_LEFTY, true);
    s->thumb[2] = port_axis(port, SDL_GAMEPAD_AXIS_RIGHTX, false);
    s->thumb[3] = port_axis(port, SDL_GAMEPAD_AXIS_RIGHTY, true);

    if (kb) {
        const bool *k = SDL_GetKeyboardState(NULL);
        int16_t lx, ly, rx, ry;

        /* Keys win over a resting stick, not over a held one. */
        lx = axis_from_keys(k, SDL_SCANCODE_A, SDL_SCANCODE_D);
        ly = axis_from_keys(k, SDL_SCANCODE_S, SDL_SCANCODE_W);
        rx = axis_from_keys(k, SDL_SCANCODE_J, SDL_SCANCODE_L);
        ry = axis_from_keys(k, SDL_SCANCODE_K, SDL_SCANCODE_I);
        if (lx) s->thumb[0] = lx;
        if (ly) s->thumb[1] = ly;
        {   /* Mouse aim: the mouse's motion this frame tilts the left stick,
             * full over at about 15 pixels a frame at speed 100 %, so the
             * game's own aiming (its speed, limits, camera follow) moves the
             * reticle. A still mouse leaves the stick to the controller. */
            float dx, dy, k = (float)mdr_settings_get()->mouse_speed / 100.0f * (32767.0f / 15.0f);
            mdr_mouse_take(&dx, &dy);
            if (dx != 0.0f)
                s->thumb[0] = clamp16((int)(dx * k));
            if (dy != 0.0f)
                s->thumb[1] = clamp16((int)(-dy * k));
        }
        if (rx) s->thumb[2] = rx;
        if (ry) s->thumb[3] = ry;
    }
    if (port == 0) {
#ifdef __ANDROID__
        /* The on-screen controls, as the first controller too (src/android/). */
        mdr_touch_add(&s->buttons, s->analog, s->thumb);
#endif
        apply_script(0, s);
        skip_logos(s);
    } else
        apply_script(port, s);
    {   /* The options overlay keeps the game's input while it is open. */
        bool any = s->buttons != 0;
        for (int i = 0; i < 8; i++)
            any |= s->analog[i] > 30;
        for (int i = 0; i < 4; i++)
            any |= s->thumb[i] > 8000 || s->thumb[i] < -8000;
        if (mdr_overlay_blocks_input(port, any))
            memset(s, 0, sizeof *s);
    }
}

static uint32_t visible_mask(void)
{
    if (!init_ms)
        init_ms = SDL_GetTicks();
    return SDL_GetTicks() - init_ms >= ENUMERATION_MS ? connected_mask() : 0;
}

/* Bring the device-type table's masks up to date; returns the current one. */
static uint32_t update_type(void)
{
    uint32_t now, before;

    refresh_pads();
    now = visible_mask();
    before = MEM32(TYPE_GAMEPAD + TYPE_CURRENT);
    MEM32(TYPE_GAMEPAD + TYPE_CHANGED) |= before ^ now;
    MEM32(TYPE_GAMEPAD + TYPE_CURRENT) = now;
    for (int p = 0; p < PORTS; p++)
        if (records[p])
            MEM8(MEM32(records[p] + REC_DEVICE) + DEV_FLAGS) = (now & (1u << p)) ? 0 : DEV_REMOVED;
    return now;
}

static int port_of(uint32_t handle)
{
    for (int p = 0; p < PORTS; p++)
        if (handle && handle == records[p])
            return (MEM32(TYPE_GAMEPAD + TYPE_CURRENT) & (1u << p)) ? p : -1;
    return -1;
}

/* ── XAPI entry points ──────────────────────────────────────────────── */

/* VOID XInitDevices(DWORD, PXDEVICE_PREALLOC_TYPE): the original still runs
 * (it sets up XAPI's tables); we only note the time. */
void sub_0028DBEC_enter(void)
{
    init_ms = SDL_GetTicks();
}

/* DWORD XGetDevices(PXPP_DEVICE_TYPE DeviceType): `ret 4`. */
void sub_0028E5FD(void)
{
    uint32_t now;

    if (ARG(0) != TYPE_GAMEPAD)
        RETURN(4, 0);
    now = update_type();
    MEM32(TYPE_GAMEPAD + TYPE_PREVIOUS) = now;
    MEM32(TYPE_GAMEPAD + TYPE_CHANGED) = 0;
    RETURN(4, now);
}

/* BOOL XGetDeviceChanges(PXPP_DEVICE_TYPE, PDWORD pInsertions,
 * PDWORD pRemovals): `ret 0xc`. 3911's reads the type's masks (+0 now, +4
 * changed, +8 previous) itself: the original runs, on masks made current
 * here first. */
void sub_0028E61F_enter(void)
{
    if (ARG(0) == TYPE_GAMEPAD)
        update_type();
}

/* HANDLE XInputOpen(PXPP_DEVICE_TYPE, DWORD dwPort, DWORD dwSlot,
 *                   PXINPUT_POLLING_PARAMETERS) */
void sub_0028F1C3(void)
{
    uint32_t type = ARG(0), port = ARG(1);

    if (type != TYPE_GAMEPAD || port >= PORTS || !(update_type() & (1u << port)))
        RETURN(16, 0);
    if (!records[port]) {
        uint32_t rec = xbox_HeapAlloc(REC_SIZE, 16), dev = xbox_HeapAlloc(DEV_SIZE, 16);
        if (!rec || !dev)
            RETURN(16, 0);
        memset((void *)XBOX_PTR(rec), 0, REC_SIZE);
        memset((void *)XBOX_PTR(dev), 0, DEV_SIZE);
        MEM32(rec + REC_DEVICE) = dev;
        records[port] = rec;
    }
    MEM8(MEM32(records[port] + REC_DEVICE) + DEV_FLAGS) = 0;
    SDL_Log("input: game opened controller port %u", port + 1);
    RETURN(16, records[port]);
}

/* VOID XInputClose(HANDLE) */
void sub_0028F238(void)
{
    RETURN(4, 0);
}


/* DWORD XInputGetState(HANDLE, PXINPUT_STATE)
 * { DWORD dwPacketNumber; WORD wButtons; BYTE bAnalogButtons[8];
 *   SHORT sThumbLX, sThumbLY, sThumbRX, sThumbRY; } */
void sub_0028F244(void)
{
    uint32_t st = ARG(1);
    int port = port_of(ARG(0));
    pad_state s;

    update_type();
    if (port < 0)
        RETURN(8, ERROR_DEVICE_NOT_CONNECTED);
    read_port(port, &s);
    /* The packet number tells the game whether anything changed. */
    if (memcmp(&s, &last[port], sizeof s) != 0) {
        last[port] = s;
        packet[port]++;
    }
    {   /* The device record keeps the last report, as XPP's does. */
        uint32_t r = records[port] + REC_REPORT;
        MEM32(records[port] + REC_PACKET) = packet[port];
        MEM8(r + 0) = 0;
        MEM8(r + 1) = 20;
        MEM16(r + 2) = s.buttons;
        for (int i = 0; i < 8; i++)
            MEM8(r + 4 + i) = s.analog[i];
        for (int i = 0; i < 4; i++)
            MEM16(r + 12 + 2 * i) = (uint16_t)s.thumb[i];
    }
    if (st) {
        MEM32(st + 0) = packet[port];
        MEM16(st + 4) = s.buttons;
        for (int i = 0; i < 8; i++)
            MEM8(st + 6 + i) = s.analog[i];
        for (int i = 0; i < 4; i++)
            MEM16(st + 14 + 2 * i) = (uint16_t)s.thumb[i];
    }
    RETURN(8, ERROR_SUCCESS);
}



/* A warm reboot (src/guest/guest.c): the device records were the old boot's;
 * XInitDevices and XInputOpen make them again. The gamepads stay open. */
void mdr_input_reboot(void)
{
    memset(packet, 0, sizeof packet);
    memset(last, 0, sizeof last);
    memset(records, 0, sizeof records);
    init_ms = 0;
}
