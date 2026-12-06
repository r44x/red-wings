/* The PSP's buttons and their default keys. No SDL here, so the overlay's test can use them.
   IN_A..IN_Y are the pad's south, east, west and north buttons: Cross, Circle, Square, Triangle
   (which one confirms is the game's choice, and differs between the Japanese and Western builds). */
#include "platform/input.h"

const char *const input_action_names[INPUT_KEYS] = {"Up", "Down", "Left", "Right", "Cross", "Circle",
                                                    "Square", "Triangle", "L", "R", "Start", "Select"};

void input_default_keys(int keys[INPUT_KEYS])
{
    /* SDL scancodes: arrows, X Z S A, Q W, Enter, Backspace (the same keys on every layout) */
    static const int def[INPUT_KEYS] = {82, 81, 80, 79, 27, 29, 22, 4, 20, 26, 40, 42};
    for (int i = 0; i < INPUT_KEYS; i++) keys[i] = def[i];
}
