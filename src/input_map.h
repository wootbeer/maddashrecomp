#ifndef MDR_INPUT_MAP_H
#define MDR_INPUT_MAP_H

/*
 * Which key and which controller button play each Xbox button, changed in
 * the options overlay (Controls) and saved with the settings. The sticks
 * stay where they are: the left and right sticks, and WASD/IJKL on the
 * keyboard.
 */

#include <SDL3/SDL.h>
#include <stdbool.h>
#include <stddef.h>

enum {
    MDR_IN_A, MDR_IN_B, MDR_IN_X, MDR_IN_Y, MDR_IN_BLACK, MDR_IN_WHITE, MDR_IN_LTRIG, MDR_IN_RTRIG,
    MDR_IN_START, MDR_IN_BACK, MDR_IN_UP, MDR_IN_DOWN, MDR_IN_LEFT, MDR_IN_RIGHT, MDR_IN_LTHUMB, MDR_IN_RTHUMB,
    MDR_IN_COUNT
};

/* A controller input: a button (SDL_GamepadButton), a trigger
 * (MDR_PAD_AXIS + SDL_GamepadAxis), or none (-1). */
#define MDR_PAD_AXIS 100

typedef struct mdr_binding {
    SDL_Scancode key;       /* SDL_SCANCODE_UNKNOWN: none */
    int          pad;
    int          mouse;     /* SDL_BUTTON_LEFT..X2, 0: none */
} mdr_binding;

#define MDR_PLAYERS 4

mdr_binding *mdr_input_bindings(void);          /* player 1's: MDR_IN_COUNT of them */
mdr_binding *mdr_input_bindings_for(int player);   /* player 0-3's */
const char *mdr_input_button_name(int b);       /* "A", "Start", ... */
void mdr_input_reset(void);                     /* the defaults, every player */
void mdr_input_reset_player(int player);
/* How far a binding's controller input is pressed, 0..255 (triggers are
 * analog, buttons 0 or 255); 0 without a controller. */
int mdr_input_pad_level(SDL_Gamepad *g, int pad);
const char *mdr_input_pad_name(int pad);        /* "a", "lefttrigger", "-" */
const char *mdr_input_mouse_name(int mouse);    /* "left", ... "-" */
const char *mdr_input_pad_label(int pad);       /* short, for the menu: "A", "RB", "LT" */

/* Mouse motion while the game has the mouse (renderer.c adds it, in window
 * pixels; input_hle.c takes it once a game frame). */
void mdr_mouse_add(float dx, float dy);
void mdr_mouse_take(float *dx, float *dy);
/* Whether the game has the mouse (held in the window): mouse buttons play
 * the game only then, so the click that takes the mouse back does not. */
void mdr_mouse_set_captured(bool on);
SDL_MouseButtonFlags mdr_mouse_buttons(void);    /* none while not captured */

/* Quick taps: a press and release that both come between two of the game's
 * reads were never seen, as a read looks only at what is held then. Each
 * press is noted as SDL takes it (an event watch), and a read takes the
 * notes: held or tapped is pressed, so a tap is pressed for one read. */
void mdr_input_watch_taps(void);                /* start noting (once) */
void mdr_input_take_kb_taps(bool keys[SDL_SCANCODE_COUNT], SDL_MouseButtonFlags *mouse);
Uint32 mdr_input_take_pad_taps(SDL_Gamepad *g); /* bit n: SDL_GamepadButton n */
void mdr_input_drop_taps(void);

/* Local multiplayer (Gameplay > Local multiplayer, src/hle/input_hle.c):
 * which device plays each player. Assigned in the menu (Assign players):
 * each player in turn presses a button on their controller, or a key for
 * the keyboard and mouse. Unassigned: the keyboard and the first controller
 * play player 1, further controllers players 2-4 in the order they came. */
enum { MDR_DEV_NONE, MDR_DEV_KEYBOARD, MDR_DEV_PAD };
typedef struct mdr_player_dev {
    int            kind;        /* MDR_DEV_* */
    SDL_JoystickID id;          /* the controller this run (0: find it by guid) */
    char           guid[33];    /* SDL's GUID string: the kind of controller */
    char           name[40];
} mdr_player_dev;

bool mdr_players_assigned(void);
void mdr_player_device(int player, mdr_player_dev *out);
/* The controller that is theirs this run, in place of was (as read). */
void mdr_player_found(int player, SDL_JoystickID was, SDL_JoystickID id);
void mdr_players_auto(void);                    /* back to the automatic order */
/* Assigning (main thread): start, then each event; the next player to
 * assign, or -1 once done (all four, Escape or F1, or an assigned device
 * pressed again). True: the event was taken. */
void mdr_players_assign_start(void);
int mdr_players_assigning(void);
bool mdr_players_assign_event(const SDL_Event *ev);
/* Around the settings save's reload of the ini: every player's bindings
 * and devices kept, then put back. */
void mdr_input_hold(void);
void mdr_input_restore(void);

/* Settings file lines (config.c): key_<button>=<key name>,
 * pad_<button>=<controller input name>, mouse_<button>=..., player 1's; the
 * same with p2_ .. p4_ for the others; player1..4=keyboard|pad:<guid>:<name>
 * once assigned. */
bool mdr_input_load_line(const char *name, const char *value);
size_t mdr_input_save(char *out, size_t cap);

#endif
