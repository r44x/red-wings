/* Controller input (SDL3): the keyboard and the gamepads, as one pad of the console.
   Template: rename the actions to the console's buttons (input_actions.c) and map pad_state to what
   the machine reads (SMPC report, HID shared memory ...). Gamepad buttons map by position by default
   (the bottom face button is the console's bottom button), or by label. Used from the main thread. */
#ifndef RW_PLATFORM_INPUT_H
#define RW_PLATFORM_INPUT_H

#include <stdbool.h>
#include <stdint.h>

/* The console's buttons, in this order (names in input_action_names). */
enum { IN_UP, IN_DOWN, IN_LEFT, IN_RIGHT, IN_A, IN_B, IN_X, IN_Y, IN_L, IN_R, IN_START, IN_SELECT, INPUT_KEYS };

typedef struct {
    uint32_t buttons;           /* bit IN_x set while held */
    int16_t lx, ly, rx, ry;     /* sticks, -32768..32767 */
    bool menu;                  /* F1 or L3+R3 pressed since the last read: open the overlay */
} pad_state;

extern const char *const input_action_names[INPUT_KEYS];
void input_default_keys(int keys[INPUT_KEYS]);   /* SDL scancodes */

/* The keyboard bindings and the gamepad layout (by position, or by label). */
void input_configure(const int keys[INPUT_KEYS], bool pad_by_label);
/* The same with keys by name, as the overlay saves them ("Space", "Left Shift"); an unknown or empty
   name leaves the action without a key. */
void input_configure_names(const char *const names[INPUT_KEYS], bool pad_by_label);
/* The gamepad bindings by the overlay's names ("south", "lb", "dpad_up", "stick_l_left" ...); an empty
   or unknown name leaves the action without a button. NULL: back to the layout by position. */
void input_configure_pad(const char *const names[INPUT_KEYS]);
/* Which devices the game reads: the overlay's p1_device value. "auto" (or NULL) the keyboard and
   every controller, "keyboard" the keyboard alone, "pad:<SDL GUID>" that controller alone, "none"
   nothing. F1 and L3+R3 open the overlay whatever it is. */
void input_set_device(const char *value);
/* Every SDL event the window receives (an SDL_Event *). */
void input_event(const void *sdl_event);
void input_read(pad_state *out);
void input_close(void);

#endif
