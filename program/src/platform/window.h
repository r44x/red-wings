/* The window (SDL3): shows RGBA pictures (the launcher's canvas, the overlay, a software-rendered
   game frame) letterboxed with SDL's 2D renderer, and hands events to input.c.
   Template: a console drawn with a GPU API (OpenGL, Vulkan) replaces this with its own context, as
   Penguin-Explosion did; keep the same functions so the launcher and overlay don't change. */
#ifndef RW_PLATFORM_WINDOW_H
#define RW_PLATFORM_WINDOW_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

bool win_open(const char *title, int w, int h, char *msg, size_t cap);
/* The launcher's window: RGBA pictures through win_present_frame, nothing else. Here the same as
   win_open; a project whose game window is OpenGL or Vulkan opens a plain 2D renderer here, so the
   template's launcher_gui.c stays the same file in every project. */
bool win_open_canvas(const char *title, int w, int h, char *msg, size_t cap);
void win_close(void);
/* Handles pending events; false once the user closed the window. */
bool win_pump(void);

/* Shows an RGBA picture of w x h, scaled to fit (smooth: linear, else nearest). */
void win_present(const uint8_t *rgba, int w, int h, bool smooth);

/* A frame in layers, put together by the GPU: the picture scaled to fit, a dim over the whole
   window, and a straight-alpha layer shown 1:1 at (lx, ly) in window pixels. The layer is uploaded
   only when layer_changed (the first time, it always is), and its texture is let go of once a frame
   comes without it. Nothing here is drawn on the CPU or allocated at the window's size. */
typedef struct {
    const uint8_t *rgba;    /* NULL: black */
    int w, h;
    bool smooth;
    uint8_t dim_r, dim_g, dim_b, dim_a;   /* dim_a 0: none */
    const uint8_t *layer;   /* NULL: none */
    int lx, ly, lw, lh;
    bool layer_changed;
} win_frame;
void win_present_frame(const win_frame *f);
/* The game's picture fills the whole window instead of keeping its shape (off by default). */
void win_set_stretch(bool on);

/* Saves the next frame shown to a BMP file; win_capture_ok() says whether it worked. */
void win_capture_next(const char *path);
bool win_capture_ok(void);

/* Keys for menus, pressed since the last call (then cleared). */
enum { WIN_KEY_F1 = 1, WIN_KEY_UP = 2, WIN_KEY_DOWN = 4, WIN_KEY_LEFT = 8, WIN_KEY_RIGHT = 16, WIN_KEY_ENTER = 32,
       WIN_KEY_ESCAPE = 64, WIN_KEY_TAB = 128 };
unsigned win_keys_pressed(void);
bool win_fullscreen(void);
/* How much bigger than at 100% the display wants things drawn (its scale: 1.5 at 150%), and the
   window's pixels per window unit (2 on a Retina display, 1 on Windows). */
float win_display_scale(void);
float win_pixel_density(void);
/* The window's size and its smallest, in window units; centred (kept as is in full screen). */
void win_set_size(int w, int h, int min_w, int min_h);
void win_set_fullscreen(bool on);
void win_set_vsync(bool on);

/* Keys as SDL scancodes (the same on every layout): the last one pressed since the previous call
   (-1 if none), and their names. */
int win_last_key(void);
const char *win_key_name(int key);
#define WIN_KEY_CODE_ESCAPE 41

/* The window's size in pixels (the overlay draws at it), and the SDL_Window (file dialogs). */
void win_pixel_size(int *w, int *h);
void *win_sdl_window(void);
/* Sees every event first (an SDL_Event *); returning true keeps it from the game's input. */
void win_set_event_hook(bool (*hook)(void *sdl_event));

/* Shows a folder in the system's file manager. */
bool win_open_folder(const char *path);

#endif
