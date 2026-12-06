#include "platform/window.h"

#include "platform/input.h"

#include <SDL3/SDL.h>
#include <stdio.h>
#include <string.h>

static SDL_Window *win;
static SDL_Renderer *ren;
static SDL_Texture *tex, *layer_tex;
static int tex_w, tex_h, layer_w, layer_h;
static char capture_path[1024];
static bool capture_ok;
static unsigned keys_pressed;
static int last_key = -1;
static bool (*event_hook)(void *sdl_event);
static bool stretch;

void win_set_stretch(bool on) { stretch = on; }

void win_set_event_hook(bool (*hook)(void *sdl_event)) { event_hook = hook; }
void *win_sdl_window(void) { return win; }

void win_pixel_size(int *w, int *h)
{
    *w = *h = 0;
    if (ren) SDL_GetCurrentRenderOutputSize(ren, w, h);
}

bool win_open(const char *title, int w, int h, char *msg, size_t cap)
{
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
        snprintf(msg, cap, "no window: %s", SDL_GetError());
        return false;
    }
    if (!SDL_CreateWindowAndRenderer(title, w, h, SDL_WINDOW_RESIZABLE, &win, &ren)) {
        snprintf(msg, cap, "no window: %s", SDL_GetError());
        SDL_Quit();
        return false;
    }
    SDL_SetRenderVSync(ren, 1);
    return true;
}

bool win_open_canvas(const char *title, int w, int h, char *msg, size_t cap) { return win_open(title, w, h, msg, cap); }

void win_close(void)
{
    input_close();
    if (tex) SDL_DestroyTexture(tex);
    if (layer_tex) SDL_DestroyTexture(layer_tex);
    if (ren) SDL_DestroyRenderer(ren);
    if (win) SDL_DestroyWindow(win);
    tex = layer_tex = NULL;
    ren = NULL;
    win = NULL;
    SDL_Quit();
}

static unsigned key_bit(SDL_Scancode s)
{
    switch (s) {
    case SDL_SCANCODE_F1: return WIN_KEY_F1;
    case SDL_SCANCODE_UP: return WIN_KEY_UP;
    case SDL_SCANCODE_DOWN: return WIN_KEY_DOWN;
    case SDL_SCANCODE_LEFT: return WIN_KEY_LEFT;
    case SDL_SCANCODE_RIGHT: return WIN_KEY_RIGHT;
    case SDL_SCANCODE_RETURN: case SDL_SCANCODE_KP_ENTER: return WIN_KEY_ENTER;
    case SDL_SCANCODE_ESCAPE: return WIN_KEY_ESCAPE;
    case SDL_SCANCODE_TAB: return WIN_KEY_TAB;
    default: return 0;
    }
}

bool win_pump(void)
{
    SDL_Event e;
    bool open = true;
    while (SDL_PollEvent(&e)) {
        /* the hook first: the launcher asks before it closes (a hook that keeps a close request) */
        if (event_hook && event_hook(&e)) continue;   /* the overlay's, the launcher's */
        if (e.type == SDL_EVENT_QUIT || e.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) open = false;
        input_event(&e);
        if (e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat) {
            keys_pressed |= key_bit(e.key.scancode);
            last_key = (int)e.key.scancode;
            if (e.key.scancode == SDL_SCANCODE_F11) win_set_fullscreen(!win_fullscreen());
        }
    }
    return open;
}

/* A streaming texture of w x h, made again only when the size changes. */
static SDL_Texture *texture_of(SDL_Texture **t, int *tw, int *th, int w, int h, bool *fresh)
{
    if (*t && *tw == w && *th == h) return *t;
    if (*t) SDL_DestroyTexture(*t);
    *t = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STREAMING, w, h);   /* RGBA bytes */
    *tw = w;
    *th = h;
    if (fresh) *fresh = true;
    return *t;
}

void win_present_frame(const win_frame *f)
{
    int ow, oh;
    if (!ren) return;
    SDL_GetCurrentRenderOutputSize(ren, &ow, &oh);
    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_NONE);
    SDL_SetRenderDrawColor(ren, 0, 0, 0, 255);
    SDL_RenderClear(ren);
    if (f->rgba && f->w > 0 && f->h > 0 && texture_of(&tex, &tex_w, &tex_h, f->w, f->h, NULL)) {
        float scale = (float)ow / (float)f->w < (float)oh / (float)f->h ? (float)ow / (float)f->w : (float)oh / (float)f->h;
        SDL_FRect dst;
        dst.w = stretch ? (float)ow : (float)f->w * scale;
        dst.h = stretch ? (float)oh : (float)f->h * scale;
        dst.x = ((float)ow - dst.w) / 2;
        dst.y = ((float)oh - dst.h) / 2;
        SDL_SetTextureScaleMode(tex, f->smooth ? SDL_SCALEMODE_LINEAR : SDL_SCALEMODE_NEAREST);
        SDL_UpdateTexture(tex, NULL, f->rgba, f->w * 4);
        SDL_RenderTexture(ren, tex, NULL, &dst);
    }
    if (f->dim_a) {
        SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
        SDL_SetRenderDrawColor(ren, f->dim_r, f->dim_g, f->dim_b, f->dim_a);
        SDL_RenderFillRect(ren, NULL);
    }
    if (f->layer && f->lw > 0 && f->lh > 0) {
        bool fresh = false;
        if (texture_of(&layer_tex, &layer_w, &layer_h, f->lw, f->lh, &fresh)) {
            SDL_FRect dst = {(float)f->lx, (float)f->ly, (float)f->lw, (float)f->lh};
            if (fresh) {
                SDL_SetTextureBlendMode(layer_tex, SDL_BLENDMODE_BLEND);   /* straight alpha */
                SDL_SetTextureScaleMode(layer_tex, SDL_SCALEMODE_NEAREST);
            }
            if (fresh || f->layer_changed) SDL_UpdateTexture(layer_tex, NULL, f->layer, f->lw * 4);
            SDL_RenderTexture(ren, layer_tex, NULL, &dst);
        }
    } else if (layer_tex) {
        SDL_DestroyTexture(layer_tex);
        layer_tex = NULL;
    }
    if (capture_path[0]) {
        SDL_Surface *shot = SDL_RenderReadPixels(ren, NULL);
        capture_ok = shot && SDL_SaveBMP(shot, capture_path);
        SDL_DestroySurface(shot);
        capture_path[0] = 0;
    }
    SDL_RenderPresent(ren);
}

void win_present(const uint8_t *rgba, int w, int h, bool smooth)
{
    win_frame f;
    memset(&f, 0, sizeof f);
    f.rgba = rgba;
    f.w = w;
    f.h = h;
    f.smooth = smooth;
    win_present_frame(&f);
}

void win_capture_next(const char *path)
{
    snprintf(capture_path, sizeof capture_path, "%s", path);
    capture_ok = false;
}

bool win_capture_ok(void) { return capture_ok; }

unsigned win_keys_pressed(void)
{
    unsigned k = keys_pressed;
    keys_pressed = 0;
    return k;
}

float win_display_scale(void)
{
    float s = win ? SDL_GetWindowDisplayScale(win) : 1.0f;
    return s > 0 ? s : 1.0f;
}

float win_pixel_density(void)
{
    float d = win ? SDL_GetWindowPixelDensity(win) : 1.0f;
    return d > 0 ? d : 1.0f;
}

void win_set_size(int w, int h, int min_w, int min_h)
{
    if (!win) return;
    SDL_SetWindowMinimumSize(win, min_w, min_h);
    if (!win_fullscreen()) {
        SDL_SetWindowSize(win, w, h);
        SDL_SetWindowPosition(win, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
    }
}

bool win_fullscreen(void) { return win && (SDL_GetWindowFlags(win) & SDL_WINDOW_FULLSCREEN) != 0; }
void win_set_fullscreen(bool on) { if (win) SDL_SetWindowFullscreen(win, on); }
void win_set_vsync(bool on) { if (ren) SDL_SetRenderVSync(ren, on ? 1 : 0); }

int win_last_key(void)
{
    int k = last_key;
    last_key = -1;
    return k;
}

const char *win_key_name(int key)
{
    const char *n = SDL_GetScancodeName((SDL_Scancode)key);
    return n && n[0] ? n : "?";
}

bool win_open_folder(const char *path)
{
    char url[1200];
    snprintf(url, sizeof url, "file:///%s", path[0] == '/' ? path + 1 : path);
    return SDL_OpenURL(url);
}
