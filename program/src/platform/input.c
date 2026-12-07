#include "platform/input.h"

#include <SDL3/SDL.h>
#include <string.h>

/* Every connected gamepad stays open; which ones the game reads is the overlay's device choice. */
#define MAX_PADS 8
static SDL_Gamepad *pads[MAX_PADS];
static int npads;
static int keys[INPUT_KEYS];
static bool by_label, keys_set;
static bool held_keys[INPUT_KEYS];
static bool menu_pressed;
static bool use_keys = true, all_pads = true;   /* "auto" */
static char only_pad[64];                        /* "pad:<GUID>": that controller's GUID */

void input_set_device(const char *value)
{
    use_keys = !value || !value[0] || strcmp(value, "auto") == 0 || strcmp(value, "keyboard") == 0;
    all_pads = !value || !value[0] || strcmp(value, "auto") == 0;
    only_pad[0] = 0;
    if (value && strncmp(value, "pad:", 4) == 0) {
        size_t n = strlen(value + 4);
        if (n >= sizeof only_pad) n = sizeof only_pad - 1;
        memcpy(only_pad, value + 4, n);
        only_pad[n] = 0;
    }
    if (!use_keys) memset(held_keys, 0, sizeof held_keys);
}

/* the overlay's device choice: "auto" every controller, "pad:<GUID>" that one ("keyboard", "none": none) */
static bool pad_chosen(SDL_Gamepad *p)
{
    char guid[64];
    if (all_pads) return true;
    if (!only_pad[0]) return false;
    SDL_GUIDToString(SDL_GetGamepadGUIDForID(SDL_GetGamepadID(p)), guid, (int)sizeof guid);
    return strcmp(guid, only_pad) == 0;
}

void input_configure(const int k[INPUT_KEYS], bool pad_by_label)
{
    memcpy(keys, k, sizeof keys);
    by_label = pad_by_label;
    keys_set = true;
}

void input_configure_names(const char *const names[INPUT_KEYS], bool pad_by_label)
{
    int k[INPUT_KEYS];
    for (int i = 0; i < INPUT_KEYS; i++) {
        SDL_Scancode sc = names[i] && names[i][0] ? SDL_GetScancodeFromName(names[i]) : SDL_SCANCODE_UNKNOWN;
        k[i] = sc == SDL_SCANCODE_UNKNOWN ? -1 : (int)sc;
    }
    input_configure(k, pad_by_label);
}

/* A gamepad binding: a button, or one direction of an axis (sign -1 / +1). */
typedef struct { int button, axis, sign; } pad_bind;
static pad_bind pad_binds[INPUT_KEYS];
static bool pad_set;

void input_configure_pad(const char *const names[INPUT_KEYS])
{
    static const struct { const char *name; int button, axis, sign; } table[] = {
        {"south", SDL_GAMEPAD_BUTTON_SOUTH, -1, 0}, {"east", SDL_GAMEPAD_BUTTON_EAST, -1, 0},
        {"west", SDL_GAMEPAD_BUTTON_WEST, -1, 0}, {"north", SDL_GAMEPAD_BUTTON_NORTH, -1, 0},
        {"lb", SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, -1, 0}, {"rb", SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, -1, 0},
        {"start", SDL_GAMEPAD_BUTTON_START, -1, 0}, {"back", SDL_GAMEPAD_BUTTON_BACK, -1, 0},
        {"guide", SDL_GAMEPAD_BUTTON_GUIDE, -1, 0}, {"l3", SDL_GAMEPAD_BUTTON_LEFT_STICK, -1, 0},
        {"r3", SDL_GAMEPAD_BUTTON_RIGHT_STICK, -1, 0},
        {"dpad_up", SDL_GAMEPAD_BUTTON_DPAD_UP, -1, 0}, {"dpad_down", SDL_GAMEPAD_BUTTON_DPAD_DOWN, -1, 0},
        {"dpad_left", SDL_GAMEPAD_BUTTON_DPAD_LEFT, -1, 0}, {"dpad_right", SDL_GAMEPAD_BUTTON_DPAD_RIGHT, -1, 0},
        {"lt", -1, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, 1}, {"rt", -1, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, 1},
        {"stick_l_up", -1, SDL_GAMEPAD_AXIS_LEFTY, -1}, {"stick_l_down", -1, SDL_GAMEPAD_AXIS_LEFTY, 1},
        {"stick_l_left", -1, SDL_GAMEPAD_AXIS_LEFTX, -1}, {"stick_l_right", -1, SDL_GAMEPAD_AXIS_LEFTX, 1},
        {"stick_r_up", -1, SDL_GAMEPAD_AXIS_RIGHTY, -1}, {"stick_r_down", -1, SDL_GAMEPAD_AXIS_RIGHTY, 1},
        {"stick_r_left", -1, SDL_GAMEPAD_AXIS_RIGHTX, -1}, {"stick_r_right", -1, SDL_GAMEPAD_AXIS_RIGHTX, 1},
    };
    pad_set = names != NULL;
    if (!names) return;
    for (int i = 0; i < INPUT_KEYS; i++) {
        pad_binds[i].button = pad_binds[i].axis = -1;
        pad_binds[i].sign = 0;
        for (size_t k = 0; names[i] && k < sizeof table / sizeof table[0]; k++)
            if (strcmp(names[i], table[k].name) == 0) {
                pad_binds[i].button = table[k].button;
                pad_binds[i].axis = table[k].axis;
                pad_binds[i].sign = table[k].sign;
            }
    }
}

static void add_pad(SDL_JoystickID id)
{
    for (int i = 0; i < npads; i++)
        if (SDL_GetGamepadID(pads[i]) == id) return;
    if (npads < MAX_PADS && (pads[npads] = SDL_OpenGamepad(id)) != NULL) npads++;
}

static void open_pads(void)
{
    int n = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&n);
    for (int i = 0; ids && i < n; i++) add_pad(ids[i]);
    SDL_free(ids);
}

void input_event(const void *sdl_event)
{
    const SDL_Event *e = sdl_event;
    if (!keys_set) {
        input_default_keys(keys);
        keys_set = true;
    }
    switch (e->type) {
    case SDL_EVENT_GAMEPAD_ADDED:
        add_pad(e->gdevice.which);
        break;
    case SDL_EVENT_GAMEPAD_REMOVED:
        for (int i = 0; i < npads; i++)
            if (SDL_GetGamepadID(pads[i]) == e->gdevice.which) {
                SDL_CloseGamepad(pads[i]);
                pads[i] = pads[--npads];
                break;
            }
        break;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
        /* L3+R3 on any controller opens the overlay, whatever the device choice (Esc never does:
           Steam Input maps B to Esc) */
        if (e->gbutton.button == SDL_GAMEPAD_BUTTON_LEFT_STICK || e->gbutton.button == SDL_GAMEPAD_BUTTON_RIGHT_STICK) {
            SDL_Gamepad *p = SDL_GetGamepadFromID(e->gbutton.which);
            if (p && SDL_GetGamepadButton(p, SDL_GAMEPAD_BUTTON_LEFT_STICK) &&
                SDL_GetGamepadButton(p, SDL_GAMEPAD_BUTTON_RIGHT_STICK))
                menu_pressed = true;
        }
        break;
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP:
        if (e->key.scancode == SDL_SCANCODE_F1 && e->key.down && !e->key.repeat) menu_pressed = true;
        for (int i = 0; i < INPUT_KEYS; i++)
            if ((int)e->key.scancode == keys[i]) held_keys[i] = e->key.down && use_keys;
        break;
    default:
        break;
    }
}

/* By position the bottom face button is the console's bottom button whatever its label says. */
static bool face(SDL_Gamepad *pad, SDL_GamepadButton position, SDL_GamepadButton label_button)
{
    if (!by_label) return SDL_GetGamepadButton(pad, position);
    /* by label: find the face button labelled like the console's */
    for (int b = SDL_GAMEPAD_BUTTON_SOUTH; b <= SDL_GAMEPAD_BUTTON_NORTH; b++) {
        SDL_GamepadButtonLabel l = SDL_GetGamepadButtonLabel(pad, (SDL_GamepadButton)b);
        if ((label_button == SDL_GAMEPAD_BUTTON_SOUTH && l == SDL_GAMEPAD_BUTTON_LABEL_A) ||
            (label_button == SDL_GAMEPAD_BUTTON_EAST && l == SDL_GAMEPAD_BUTTON_LABEL_B) ||
            (label_button == SDL_GAMEPAD_BUTTON_WEST && l == SDL_GAMEPAD_BUTTON_LABEL_X) ||
            (label_button == SDL_GAMEPAD_BUTTON_NORTH && l == SDL_GAMEPAD_BUTTON_LABEL_Y))
            return SDL_GetGamepadButton(pad, (SDL_GamepadButton)b);
    }
    return SDL_GetGamepadButton(pad, position);
}

/* One controller's buttons, by the overlay's bindings or by position / label. */
static uint32_t pad_buttons(SDL_Gamepad *pad)
{
    uint32_t out = 0;
    if (pad_set) {
        /* the overlay's bindings; a stick or trigger counts as pressed past half its travel */
        for (int i = 0; i < INPUT_KEYS; i++) {
            const pad_bind *b = &pad_binds[i];
            bool on = false;
            if (b->button >= 0) on = SDL_GetGamepadButton(pad, (SDL_GamepadButton)b->button);
            else if (b->axis >= 0) on = SDL_GetGamepadAxis(pad, (SDL_GamepadAxis)b->axis) * b->sign > 16384;
            if (on) out |= 1u << i;
        }
        return out;
    }
    static const struct { int action; SDL_GamepadButton b; } map[] = {
        {IN_UP, SDL_GAMEPAD_BUTTON_DPAD_UP}, {IN_DOWN, SDL_GAMEPAD_BUTTON_DPAD_DOWN},
        {IN_LEFT, SDL_GAMEPAD_BUTTON_DPAD_LEFT}, {IN_RIGHT, SDL_GAMEPAD_BUTTON_DPAD_RIGHT},
        {IN_L, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER}, {IN_R, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER},
        {IN_START, SDL_GAMEPAD_BUTTON_START}, {IN_SELECT, SDL_GAMEPAD_BUTTON_BACK},
    };
    for (size_t i = 0; i < sizeof map / sizeof map[0]; i++)
        if (SDL_GetGamepadButton(pad, map[i].b)) out |= 1u << map[i].action;
    if (face(pad, SDL_GAMEPAD_BUTTON_SOUTH, SDL_GAMEPAD_BUTTON_SOUTH)) out |= 1u << IN_A;
    if (face(pad, SDL_GAMEPAD_BUTTON_EAST, SDL_GAMEPAD_BUTTON_EAST)) out |= 1u << IN_B;
    if (face(pad, SDL_GAMEPAD_BUTTON_WEST, SDL_GAMEPAD_BUTTON_WEST)) out |= 1u << IN_X;
    if (face(pad, SDL_GAMEPAD_BUTTON_NORTH, SDL_GAMEPAD_BUTTON_NORTH)) out |= 1u << IN_Y;
    return out;
}

/* the axis furthest from centre among the chosen controllers */
static void stick(int16_t *v, int16_t x)
{
    if ((x < 0 ? -(int)x : x) > (*v < 0 ? -(int)*v : *v)) *v = x;
}

void input_read(pad_state *out)
{
    memset(out, 0, sizeof *out);
    if (!npads) open_pads();
    if (use_keys)
        for (int i = 0; i < INPUT_KEYS; i++)
            if (held_keys[i]) out->buttons |= 1u << i;
    for (int i = 0; i < npads; i++) {
        SDL_Gamepad *pad = pads[i];
        if (!pad_chosen(pad)) continue;
        out->buttons |= pad_buttons(pad);
        stick(&out->lx, SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTX));
        stick(&out->ly, SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTY));
        stick(&out->rx, SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTX));
        stick(&out->ry, SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTY));
    }
    out->menu = menu_pressed;
    menu_pressed = false;
}

void input_close(void)
{
    for (int i = 0; i < npads; i++) SDL_CloseGamepad(pads[i]);
    npads = 0;
}
