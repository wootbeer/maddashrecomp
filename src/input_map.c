/*
 * Key and controller bindings for the Xbox buttons (input_map.h). The
 * defaults are the mapping the port started with.
 */

#include "input_map.h"

#include <stdio.h>
#include <string.h>

static const struct {
    const char  *name, *ini;    /* shown; in the settings file */
    mdr_binding  def;
} buttons[MDR_IN_COUNT] = {
    [MDR_IN_A]      = { "A",       "a",      { SDL_SCANCODE_SPACE,  SDL_GAMEPAD_BUTTON_SOUTH, SDL_BUTTON_LEFT } },
    [MDR_IN_B]      = { "B",       "b",      { SDL_SCANCODE_LSHIFT, SDL_GAMEPAD_BUTTON_EAST } },
    [MDR_IN_X]      = { "X",       "x",      { SDL_SCANCODE_F,      SDL_GAMEPAD_BUTTON_WEST } },
    [MDR_IN_Y]      = { "Y",       "y",      { SDL_SCANCODE_R,      SDL_GAMEPAD_BUTTON_NORTH } },
    [MDR_IN_BLACK]  = { "Black",   "black",  { SDL_SCANCODE_C,      SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER } },
    [MDR_IN_WHITE]  = { "White",   "white",  { SDL_SCANCODE_Z,      SDL_GAMEPAD_BUTTON_LEFT_SHOULDER } },
    [MDR_IN_LTRIG]  = { "L trig",  "lt",     { SDL_SCANCODE_Q,      MDR_PAD_AXIS + SDL_GAMEPAD_AXIS_LEFT_TRIGGER } },
    [MDR_IN_RTRIG]  = { "R trig",  "rt",     { SDL_SCANCODE_E,      MDR_PAD_AXIS + SDL_GAMEPAD_AXIS_RIGHT_TRIGGER } },
    [MDR_IN_START]  = { "Start",   "start",  { SDL_SCANCODE_RETURN, SDL_GAMEPAD_BUTTON_START } },
    [MDR_IN_BACK]   = { "Back",    "back",   { SDL_SCANCODE_TAB,    SDL_GAMEPAD_BUTTON_BACK } },
    [MDR_IN_UP]     = { "D-pad up","up",     { SDL_SCANCODE_UP,     SDL_GAMEPAD_BUTTON_DPAD_UP } },
    [MDR_IN_DOWN]   = { "D-pad dn","down",   { SDL_SCANCODE_DOWN,   SDL_GAMEPAD_BUTTON_DPAD_DOWN } },
    [MDR_IN_LEFT]   = { "D-pad lt","left",   { SDL_SCANCODE_LEFT,   SDL_GAMEPAD_BUTTON_DPAD_LEFT } },
    [MDR_IN_RIGHT]  = { "D-pad rt","right",  { SDL_SCANCODE_RIGHT,  SDL_GAMEPAD_BUTTON_DPAD_RIGHT } },
    [MDR_IN_LTHUMB] = { "L stick", "lthumb", { SDL_SCANCODE_UNKNOWN, SDL_GAMEPAD_BUTTON_LEFT_STICK } },
    [MDR_IN_RTHUMB] = { "R stick", "rthumb", { SDL_SCANCODE_UNKNOWN, SDL_GAMEPAD_BUTTON_RIGHT_STICK } },
};

static mdr_binding bindings[MDR_PLAYERS][MDR_IN_COUNT];
static SDL_SpinLock mouse_lock;
static float mouse_dx, mouse_dy;
static SDL_AtomicInt mouse_held;

void mdr_mouse_set_captured(bool on)
{
    /* 2: just taken -- the buttons count once they have all been let go
     * (the click that took the mouse is not a press in the game). */
    if (!on)
        SDL_SetAtomicInt(&mouse_held, 0);
    else
        SDL_CompareAndSwapAtomicInt(&mouse_held, 0, 2);
}

SDL_MouseButtonFlags mdr_mouse_buttons(void)
{
    SDL_MouseButtonFlags b;
    int held = SDL_GetAtomicInt(&mouse_held);

    if (!held)
        return 0;
    b = SDL_GetMouseState(NULL, NULL);
    if (held == 2) {
        if (b)
            return 0;
        SDL_CompareAndSwapAtomicInt(&mouse_held, 2, 1);
    }
    return b;
}

static const char *const mouse_names[] = { "-", "left", "middle", "right", "x1", "x2" };

const char *mdr_input_pad_label(int pad)
{
    static const struct { int pad; const char *label; } labels[] = {
        { SDL_GAMEPAD_BUTTON_SOUTH, "A (south)" }, { SDL_GAMEPAD_BUTTON_EAST, "B (east)" },
        { SDL_GAMEPAD_BUTTON_WEST, "X (west)" }, { SDL_GAMEPAD_BUTTON_NORTH, "Y (north)" },
        { SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, "LB" }, { SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, "RB" },
        { SDL_GAMEPAD_BUTTON_LEFT_STICK, "LS click" }, { SDL_GAMEPAD_BUTTON_RIGHT_STICK, "RS click" },
        { SDL_GAMEPAD_BUTTON_DPAD_UP, "D-up" }, { SDL_GAMEPAD_BUTTON_DPAD_DOWN, "D-down" },
        { SDL_GAMEPAD_BUTTON_DPAD_LEFT, "D-left" }, { SDL_GAMEPAD_BUTTON_DPAD_RIGHT, "D-right" },
        { SDL_GAMEPAD_BUTTON_START, "Start" }, { SDL_GAMEPAD_BUTTON_BACK, "Back" },
        { SDL_GAMEPAD_BUTTON_GUIDE, "Guide" },
        { MDR_PAD_AXIS + SDL_GAMEPAD_AXIS_LEFT_TRIGGER, "LT" }, { MDR_PAD_AXIS + SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, "RT" },
    };
    for (size_t i = 0; i < SDL_arraysize(labels); i++)
        if (labels[i].pad == pad)
            return labels[i].label;
    return mdr_input_pad_name(pad);
}

const char *mdr_input_mouse_name(int mouse)
{
    return mouse >= 1 && mouse <= 5 ? mouse_names[mouse] : "-";
}

void mdr_mouse_add(float dx, float dy)
{
    SDL_LockSpinlock(&mouse_lock);
    mouse_dx += dx;
    mouse_dy += dy;
    SDL_UnlockSpinlock(&mouse_lock);
}

void mdr_mouse_take(float *dx, float *dy)
{
    SDL_LockSpinlock(&mouse_lock);
    *dx = mouse_dx;
    *dy = mouse_dy;
    mouse_dx = mouse_dy = 0.0f;
    SDL_UnlockSpinlock(&mouse_lock);
}
static bool ready;

mdr_binding *mdr_input_bindings_for(int player)
{
    if (!ready)
        mdr_input_reset();
    return bindings[player >= 0 && player < MDR_PLAYERS ? player : 0];
}

mdr_binding *mdr_input_bindings(void)
{
    return mdr_input_bindings_for(0);
}

const char *mdr_input_button_name(int b)
{
    return b >= 0 && b < MDR_IN_COUNT ? buttons[b].name : "?";
}

void mdr_input_reset_player(int player)
{
    for (int i = 0; i < MDR_IN_COUNT; i++)
        bindings[player][i] = buttons[i].def;
}

void mdr_input_reset(void)
{
    for (int p = 0; p < MDR_PLAYERS; p++)
        mdr_input_reset_player(p);
    ready = true;
}

/* ── Players ─────────────────────────────────────────────────────────── */

static SDL_SpinLock players_lock;
static mdr_player_dev players[MDR_PLAYERS];
static bool assigned;
/* As they were before Assign players was started. */
static mdr_player_dev players_before[MDR_PLAYERS];
static bool assigned_before;
static int assigning = -1;
static mdr_binding held_bindings[MDR_PLAYERS][MDR_IN_COUNT];
static mdr_player_dev held_players[MDR_PLAYERS];
static bool held_assigned;

void mdr_input_hold(void)
{
    mdr_input_bindings();           /* loaded first, if not yet */
    SDL_memcpy(held_bindings, bindings, sizeof bindings);
    SDL_LockSpinlock(&players_lock);
    SDL_memcpy(held_players, players, sizeof players);
    held_assigned = assigned;
    SDL_UnlockSpinlock(&players_lock);
}

void mdr_input_restore(void)
{
    SDL_memcpy(bindings, held_bindings, sizeof bindings);
    SDL_LockSpinlock(&players_lock);
    SDL_memcpy(players, held_players, sizeof players);
    assigned = held_assigned;
    SDL_UnlockSpinlock(&players_lock);
}

bool mdr_players_assigned(void)
{
    return assigned;
}

void mdr_player_device(int player, mdr_player_dev *out)
{
    SDL_LockSpinlock(&players_lock);
    *out = players[player];
    SDL_UnlockSpinlock(&players_lock);
}

void mdr_player_found(int player, SDL_JoystickID was, SDL_JoystickID id)
{
    SDL_LockSpinlock(&players_lock);
    if (players[player].kind == MDR_DEV_PAD && players[player].id == was)
        players[player].id = id;    /* not if assigned anew meanwhile (the menu's thread) */
    SDL_UnlockSpinlock(&players_lock);
}

void mdr_players_auto(void)
{
    SDL_LockSpinlock(&players_lock);
    SDL_zeroa(players);
    assigned = false;
    SDL_UnlockSpinlock(&players_lock);
    assigning = -1;
}

/* Assigning ends; with nobody assigned yet, as it was before (nobody could
 * play otherwise, not even the keyboard). */
static void assign_end(void)
{
    if (assigning == 0) {
        SDL_LockSpinlock(&players_lock);
        SDL_memcpy(players, players_before, sizeof players);
        assigned = assigned_before;
        SDL_UnlockSpinlock(&players_lock);
    }
    assigning = -1;
}

void mdr_players_assign_start(void)
{
    assign_end();
    SDL_LockSpinlock(&players_lock);
    SDL_memcpy(players_before, players, sizeof players);
    assigned_before = assigned;
    SDL_zeroa(players);
    assigned = true;
    SDL_UnlockSpinlock(&players_lock);
    assigning = 0;
}

int mdr_players_assigning(void)
{
    return assigning;
}

/* The player a device already plays, or -1. */
static int player_of(int kind, SDL_JoystickID id)
{
    for (int p = 0; p < MDR_PLAYERS; p++)
        if (players[p].kind == kind && (kind == MDR_DEV_KEYBOARD || players[p].id == id))
            return p;
    return -1;
}

bool mdr_players_assign_event(const SDL_Event *ev)
{
    mdr_player_dev d;

    if (assigning < 0)
        return false;
    SDL_zero(d);
    if (ev->type == SDL_EVENT_KEY_DOWN && !ev->key.repeat) {
        if (ev->key.key == SDLK_ESCAPE || ev->key.key == SDLK_F1) {
            assign_end();
            return true;
        }
        d.kind = MDR_DEV_KEYBOARD;
        SDL_strlcpy(d.name, "Keyboard and mouse", sizeof d.name);
    } else if (ev->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) {
        SDL_Gamepad *g = SDL_GetGamepadFromID(ev->gbutton.which);
        const char *name = g ? SDL_GetGamepadName(g) : NULL;
        d.kind = MDR_DEV_PAD;
        d.id = ev->gbutton.which;
        SDL_GUIDToString(SDL_GetGamepadGUIDForID(d.id), d.guid, sizeof d.guid);
        SDL_strlcpy(d.name, name ? name : "Controller", sizeof d.name);
    } else {
        /* the rest of a press, and motion, while waiting */
        return ev->type == SDL_EVENT_KEY_UP || ev->type == SDL_EVENT_GAMEPAD_BUTTON_UP ||
               ev->type == SDL_EVENT_GAMEPAD_AXIS_MOTION;
    }
    if (player_of(d.kind, d.id) >= 0) {     /* pressed again: done */
        assigning = -1;
        return true;
    }
    SDL_LockSpinlock(&players_lock);
    players[assigning] = d;
    SDL_UnlockSpinlock(&players_lock);
    SDL_Log("input: player %d is %s", assigning + 1, d.name);
    if (++assigning >= MDR_PLAYERS)
        assigning = -1;
    return true;
}

int mdr_input_pad_level(SDL_Gamepad *g, int pad)
{
    if (!g || pad < 0)
        return 0;
    if (pad >= MDR_PAD_AXIS) {      /* triggers are 0..32767 in SDL */
        int v = SDL_GetGamepadAxis(g, (SDL_GamepadAxis)(pad - MDR_PAD_AXIS));
        return v > 0 ? v * 255 / 32767 : 0;
    }
    return SDL_GetGamepadButton(g, (SDL_GamepadButton)pad) ? 255 : 0;
}

const char *mdr_input_pad_name(int pad)
{
    const char *s = pad < 0 ? NULL
                  : pad >= MDR_PAD_AXIS ? SDL_GetGamepadStringForAxis((SDL_GamepadAxis)(pad - MDR_PAD_AXIS))
                  : SDL_GetGamepadStringForButton((SDL_GamepadButton)pad);
    return s ? s : "-";
}

bool mdr_input_load_line(const char *name, const char *value)
{
    mdr_binding *bindings;
    int player = 0;
    bool key, pad, mouse;

    if (strncmp(name, "player", 6) == 0 && name[6] >= '1' && name[6] <= '4' && !name[7]) {
        mdr_player_dev *d = &players[name[6] - '1'];
        SDL_zerop(d);
        if (strcmp(value, "keyboard") == 0) {
            d->kind = MDR_DEV_KEYBOARD;
            SDL_strlcpy(d->name, "Keyboard and mouse", sizeof d->name);
        } else if (strncmp(value, "pad:", 4) == 0 && strlen(value) > 4 + 32 && value[4 + 32] == ':') {
            d->kind = MDR_DEV_PAD;
            SDL_strlcpy(d->guid, value + 4, sizeof d->guid);
            SDL_strlcpy(d->name, value + 4 + 33, sizeof d->name);
        }
        assigned = true;
        return true;
    }
    if (name[0] == 'p' && name[1] >= '2' && name[1] <= '4' && name[2] == '_') {
        player = name[1] - '1';
        name += 3;
    }
    bindings = mdr_input_bindings_for(player);
    key = strncmp(name, "key_", 4) == 0;
    pad = strncmp(name, "pad_", 4) == 0;
    mouse = strncmp(name, "mouse_", 6) == 0;

    if (mouse) {
        for (int i = 0; i < MDR_IN_COUNT; i++)
            if (strcmp(name + 6, buttons[i].ini) == 0) {
                bindings[i].mouse = 0;
                for (int m = 1; m <= 5; m++)
                    if (strcmp(value, mouse_names[m]) == 0)
                        bindings[i].mouse = m;
            }
        return true;
    }
    if (!key && !pad)
        return false;
    for (int i = 0; i < MDR_IN_COUNT; i++) {
        if (strcmp(name + 4, buttons[i].ini) != 0)
            continue;
        if (key) {
            bindings[i].key = strcmp(value, "-") == 0 ? SDL_SCANCODE_UNKNOWN : SDL_GetScancodeFromName(value);
        } else {
            SDL_GamepadButton b = SDL_GetGamepadButtonFromString(value);
            SDL_GamepadAxis a = SDL_GetGamepadAxisFromString(value);
            bindings[i].pad = b != SDL_GAMEPAD_BUTTON_INVALID ? (int)b
                            : a == SDL_GAMEPAD_AXIS_LEFT_TRIGGER || a == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER
                                ? MDR_PAD_AXIS + (int)a : -1;
        }
        return true;
    }
    return true;    /* a key_/pad_ line for no button we know: ignored */
}

size_t mdr_input_save(char *out, size_t cap)
{
    static const char *const prefix[MDR_PLAYERS] = { "", "p2_", "p3_", "p4_" };
    size_t n = 0;
    int w;

    for (int p = 0; p < MDR_PLAYERS; p++) {
        const mdr_binding *b = mdr_input_bindings_for(p);
        for (int i = 0; i < MDR_IN_COUNT && n < cap; i++) {
            const char *k = b[i].key != SDL_SCANCODE_UNKNOWN ? SDL_GetScancodeName(b[i].key) : "";
            w = snprintf(out + n, cap - n, "%skey_%s=%s\n%spad_%s=%s\n%smouse_%s=%s\n", prefix[p], buttons[i].ini,
                         k[0] ? k : "-", prefix[p], buttons[i].ini, mdr_input_pad_name(b[i].pad), prefix[p],
                         buttons[i].ini, mdr_input_mouse_name(b[i].mouse));
            if (w < 0)
                return n;
            n += (size_t)w;
        }
    }
    /* The window closed while assigning still waits for the first player:
     * the players from before it. */
    bool before = assigning == 0;
    for (int p = 0; (before ? assigned_before : assigned) && p < MDR_PLAYERS && n < cap; p++) {
        mdr_player_dev d;
        mdr_player_device(p, &d);
        if (before)
            d = players_before[p];
        if (d.kind == MDR_DEV_KEYBOARD)
            w = snprintf(out + n, cap - n, "player%d=keyboard\n", p + 1);
        else if (d.kind == MDR_DEV_PAD)
            w = snprintf(out + n, cap - n, "player%d=pad:%s:%s\n", p + 1, d.guid, d.name);
        else
            w = snprintf(out + n, cap - n, "player%d=none\n", p + 1);
        if (w < 0)
            break;
        n += (size_t)w;
    }
    return n < cap ? n : cap;
}
