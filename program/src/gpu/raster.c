/* The GE's software rasterizer. Command numbers from pspsdk gu/guInternal.h; argument packing
   from the gu sources that emit them (sceGuTexMode, sceGuBlendFunc, sceGuAlphaFunc, sceGuClear,
   sceGuDrawBuffer, sceGuTexImage, sceGuClutMode, sceGuViewport, sceGuOffset, sceGuDepthRange ...)
   and the constants of pspgu.h (vertex type bits, pixel formats, blend factors, test functions).

   A primitive goes: vertex decode -> transform (or screen coordinates as given, "through" mode)
   -> triangles / sprites in screen space -> per pixel: texture, texture function, colour test,
   fog, alpha test, stencil and depth tests, blending, logic operation, write masks -> VRAM. Matrices are 24-bit floats (arg << 8). Pixel
   centres are sampled at +0.5, so a sprite from x0 to x1 covers x0 .. x1-1.

   Features drawn approximately are logged once each (raster_warn); the deep test treats such a
   warning as a gap to close. */
#include "gpu/raster.h"

#include "core/thread.h"
#include "machine/hle.h"

#include <math.h>
#include <stdio.h>
#if defined(_M_X64) || defined(__SSE2__)
#include <emmintrin.h>   /* SSE2, in every x86-64 processor */
#define RW_SSE2 1
#endif
#include <stdlib.h>
#include <string.h>

/* The per-pixel functions go inside the loops that call them (each is called per fragment, and a
   call's register saving cost a fifth of the fragment's time). */
#if defined(_MSC_VER)
#define PIXEL_FN static __forceinline
#elif defined(__GNUC__)
#define PIXEL_FN static inline __attribute__((always_inline))
#else
#define PIXEL_FN static inline
#endif

enum {
    W_LIGHTING, W_STENCIL, W_TEX_MAP_MODE, W_DXT, W_TEX_FORMAT, W_FB_OUTSIDE, W_TEX_OUTSIDE, W_DEPTH_RANGE,
};

static void raster_warn(raster *r, int kind, const char *what)
{
    if (r->warned >> kind & 1) return;
    r->warned |= 1ull << kind;
    LOGW(SUB_MACHINE, "GE: %s (drawn approximately)", what);
}

static float ge_float(uint32_t arg)
{
    uint32_t bits = arg << 8;
    float f;
    memcpy(&f, &bits, 4);
    return f;
}

void raster_init(raster *r, psp *p)
{
    memset(r, 0, sizeof *r);
    r->p = p;
    r->scale = 1;
    r->reg[0x48] = r->reg[0x49] = 0x3F8000;   /* texture scale 1.0 */
}

static void hd_free(raster *r)
{
    raster_flush(r);
    for (int i = 0; i < RASTER_HD_SURFS; i++) {
        free(r->hd[i].px);
        free(r->hd[i].own);
    }
    memset(r->hd, 0, sizeof r->hd);
}

static void mt_free(raster *r);
static void fonts_free(raster *r);

void raster_free(raster *r)
{
    hd_free(r);
    mt_free(r);
    fonts_free(r);
}

void raster_set_font(raster *r, const raster_font *font)
{
    int scale = font ? 2 : 1;
    if (scale != r->scale) hd_free(r);
    r->scale = scale;
    r->font = font;
}

/* ---- the 2x text layers of the render targets (sharp text, see raster.h) ---- */

/* The 1x pixels in x0..x1, y0..y1 (exclusive) the text doesn't own, copied into the layer, each as
   a 2 x 2 block. */
static void hd_sync(raster *r, raster_hd *h, int x0, int y0, int x1, int y1)
{
    size_t hw = (size_t)h->w * 2;
    const uint8_t *src = psp_ptr(r->p, h->addr, (uint32_t)(h->w * h->rows * h->bpp));
    if (!src) return;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > h->w) x1 = h->w;
    if (y1 > h->rows) y1 = h->rows;
    for (int y = y0; y < y1; y++) {
        const uint8_t *own = h->own + (size_t)y * (size_t)h->w;
        const uint8_t *sp = src + (size_t)y * (size_t)h->w * (size_t)h->bpp;
        uint8_t *d0 = h->px + (size_t)y * 2 * hw * (size_t)h->bpp, *d1 = d0 + hw * (size_t)h->bpp;
        if (h->bpp == 4) {
            for (int x = x0; x < x1; x++) {
                uint32_t v;
                if (own[x]) continue;
                memcpy(&v, sp + (size_t)x * 4, 4);
                memcpy(d0 + (size_t)x * 8, &v, 4); memcpy(d0 + (size_t)x * 8 + 4, &v, 4);
                memcpy(d1 + (size_t)x * 8, &v, 4); memcpy(d1 + (size_t)x * 8 + 4, &v, 4);
            }
        } else {
            for (int x = x0; x < x1; x++) {
                uint16_t v;
                if (own[x]) continue;
                memcpy(&v, sp + (size_t)x * 2, 2);
                memcpy(d0 + (size_t)x * 4, &v, 2); memcpy(d0 + (size_t)x * 4 + 2, &v, 2);
                memcpy(d1 + (size_t)x * 4, &v, 2); memcpy(d1 + (size_t)x * 4 + 2, &v, 2);
            }
        }
    }
}

/* A mark: the display list that drew the text there, counted 1-255 (0: not the text's). A
   see-through primitive over text from the same list (a fade drawn over the menu) is blended into
   the text's 2x block too; over older text (a background redrawn under it) it takes the pixel back. */
static uint8_t hd_gen(const raster *r) { return (uint8_t)(r->lists % 255u + 1u); }

/* Marks x0..x1, y0..y1 (exclusive) as the text's (v, a list's mark) or not (0). */
static void hd_mark(raster_hd *h, int x0, int y0, int x1, int y1, uint8_t v)
{
    if (!v && !h->any) return;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > h->w) x1 = h->w;
    if (y1 > h->rows) y1 = h->rows;
    if (x0 >= x1) return;
    for (int y = y0; y < y1; y++) memset(h->own + (size_t)y * (size_t)h->w + (size_t)x0, v, (size_t)(x1 - x0));
    if (v) h->any = true;
}

/* x0..x1, y0..y1 (exclusive) owned by the text of list mark v, on a drawing thread (h->any was set
   as it was queued). */
static void hd_own(raster_hd *h, int x0, int y0, int x1, int y1, uint8_t v)
{
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > h->w) x1 = h->w;
    if (y1 > h->rows) y1 = h->rows;
    if (x0 >= x1) return;
    for (int y = y0; y < y1; y++) memset(h->own + (size_t)y * (size_t)h->w + (size_t)x0, v, (size_t)(x1 - x0));
}

/* The layer of the target at addr, or NULL. */
static raster_hd *hd_find(raster *r, uint32_t addr, int w, int bpp)
{
    for (int i = 0; i < RASTER_HD_SURFS; i++) {
        raster_hd *c = &r->hd[i];
        if (c->px && c->addr == addr && c->w == w && c->bpp == bpp) return c;
    }
    return NULL;
}

/* The layer of the target at addr, made (owning nothing) when there is none. */
static raster_hd *hd_get(raster *r, uint32_t addr, int w, int bpp, int rows)
{
    raster_hd *h = NULL, *lru = &r->hd[0];
    uint32_t avail = PSP_VRAM_BASE + 0x200000u > addr ? (PSP_VRAM_BASE + 0x200000u - addr) / (uint32_t)(w * bpp) : 0;
    if (addr < PSP_VRAM_BASE || avail == 0) return NULL;
    if (rows < 272) rows = 272;
    if (rows > 512) rows = 512;
    if ((uint32_t)rows > avail) rows = (int)avail;
    for (int i = 0; i < RASTER_HD_SURFS; i++) {
        raster_hd *c = &r->hd[i];
        if (c->px && c->addr == addr && c->w == w && c->bpp == bpp) { h = c; break; }
        if (!c->px || (lru->px && c->used < lru->used)) lru = c;
    }
    if (h && h->rows < rows) {   /* drawn lower than before: grow */
        uint8_t *np = realloc(h->px, (size_t)w * (size_t)rows * (size_t)(4 * bpp));
        uint8_t *no;
        if (!np) return NULL;
        h->px = np;
        no = realloc(h->own, (size_t)w * (size_t)rows);
        if (!no) return NULL;
        h->own = no;
        memset(h->own + (size_t)w * (size_t)h->rows, 0, (size_t)w * (size_t)(rows - h->rows));
        h->rows = rows;
    }
    if (!h) {
        free(lru->px);
        free(lru->own);
        memset(lru, 0, sizeof *lru);
        lru->px = malloc((size_t)w * (size_t)rows * (size_t)(4 * bpp));
        lru->own = calloc((size_t)w * (size_t)rows, 1);
        if (!lru->px || !lru->own) {
            free(lru->px);
            free(lru->own);
            memset(lru, 0, sizeof *lru);
            return NULL;
        }
        lru->addr = addr;
        lru->w = w;
        lru->bpp = bpp;
        lru->rows = rows;
        h = lru;
    }
    h->used = ++r->hd_tick;
    return h;
}

/* FNV-1a over the visible 480 x 272 of a 1x target. */
static uint64_t hd_hash(raster *r, const raster_hd *h)
{
    int rows = h->rows < 272 ? h->rows : 272, cols = h->w < 480 ? h->w : 480;
    const uint8_t *src = psp_ptr(r->p, h->addr, (uint32_t)(h->w * rows * h->bpp));
    uint64_t v = 0xCBF29CE484222325ull;
    if (!src) return 0;
    for (int y = 0; y < rows; y++) {
        const uint8_t *row = src + (size_t)y * (size_t)h->w * (size_t)h->bpp;
        for (int i = 0; i < cols * h->bpp; i += 4) {
            uint32_t w;
            memcpy(&w, row + i, 4);
            v = (v ^ w) * 0x100000001B3ull;
        }
    }
    return v;
}

void raster_lists_done(raster *r)
{
    raster_flush(r);
    r->lists++;
    for (int i = 0; i < RASTER_HD_SURFS; i++) {
        raster_hd *h = &r->hd[i];
        if (!h->px || !h->drawn || !h->any) continue;
        h->hash = hd_hash(r, h);
        h->hash_ok = true;
        h->drawn = false;
    }
}

const uint8_t *raster_hd_frame(raster *r, uint32_t addr, int w, int bpp)
{
    raster_hd *h;
    int cols = w < 480 ? w : 480;
    bool owned = false;
    raster_flush(r);
    if (r->scale < 2 || (h = hd_find(r, addr, w, bpp)) == NULL || !h->any || h->rows < 272) return NULL;
    if (!h->hash_ok || hd_hash(r, h) != h->hash) {   /* the CPU drew since: the text is gone */
        memset(h->own, 0, (size_t)h->w * (size_t)h->rows);
        h->any = false;
        return NULL;
    }
    for (int y = 0; y < 272 && !owned; y++) {
        const uint8_t *o = h->own + (size_t)y * (size_t)h->w;
        for (int x = 0; x < cols && !owned; x++) owned = o[x] != 0;
    }
    if (!owned) {   /* drawn over since */
        h->any = false;
        return NULL;
    }
    hd_sync(r, h, 0, 0, cols, 272);
    return h->px;
}

/* ---- colours: RGBA8 as uint32_t, R in the low byte (the GE's and the framebuffer's order) ---- */

static uint32_t c5650(uint32_t c)
{
    uint32_t r = c & 31, g = c >> 5 & 63, b = c >> 11 & 31;
    return (r << 3 | r >> 2) | (g << 2 | g >> 4) << 8 | (b << 3 | b >> 2) << 16 | 0xFF000000u;
}

static uint32_t c5551(uint32_t c)
{
    uint32_t r = c & 31, g = c >> 5 & 31, b = c >> 10 & 31;
    return (r << 3 | r >> 2) | (g << 3 | g >> 2) << 8 | (b << 3 | b >> 2) << 16 | (c >> 15 & 1 ? 0xFF000000u : 0);
}

static uint32_t c4444(uint32_t c)
{
    return (c & 15) * 0x11 | (c >> 4 & 15) * 0x11 << 8 | (c >> 8 & 15) * 0x11 << 16 | (c >> 12 & 15) * 0x11u << 24;
}

static uint32_t to_fmt(uint32_t c, int fmt)
{
    uint32_t r = c & 0xFF, g = c >> 8 & 0xFF, b = c >> 16 & 0xFF, a = c >> 24;
    switch (fmt) {
    case 0: return r >> 3 | (g >> 2) << 5 | (b >> 3) << 11;
    case 1: return r >> 3 | (g >> 3) << 5 | (b >> 3) << 10 | (a >> 7) << 15;
    case 2: return r >> 4 | (g >> 4) << 4 | (b >> 4) << 8 | (a >> 4) << 12;
    default: return c;
    }
}

static uint32_t from_fmt(uint32_t v, int fmt)
{
    switch (fmt) {
    case 0: return c5650(v);
    case 1: return c5551(v);
    case 2: return c4444(v);
    default: return v;
    }
}

/* ---- vertices ---- */

typedef struct {
    float x, y, z, w;   /* screen x, y, depth (0-65535) after the transform; w for perspective */
    float u, v;         /* texture coordinates in texels */
    float c[4];         /* r g b a, 0-255 */
    float s[3];         /* separate specular (LIGHT_MODE 1), added after the texture; 0-255 */
    float fog;          /* fog: 1 none, 0 all fog colour (see project) */
} vtx;

typedef struct {
    uint32_t vt;
    int tc, col, nrm, pos, wt, idx, nw, nm;
    bool through;
    int size, o_wt, o_tc, o_col, o_nrm, o_pos;
} vfmt;

static int align_to(int o, int a) { return (o + a - 1) & ~(a - 1); }

static void vfmt_decode(vfmt *f, uint32_t vt)
{
    static const int tsz[4] = {0, 1, 2, 4}, csz[8] = {0, 0, 0, 0, 2, 2, 2, 4};
    int o = 0, al = 1;
    memset(f, 0, sizeof *f);
    f->vt = vt;
    f->tc = (int)(vt & 3);
    f->col = (int)(vt >> 2 & 7);
    f->nrm = (int)(vt >> 5 & 3);
    f->pos = (int)(vt >> 7 & 3);
    f->wt = (int)(vt >> 9 & 3);
    f->idx = (int)(vt >> 11 & 3);
    f->nw = (int)(vt >> 14 & 7) + 1;
    f->nm = (int)(vt >> 18 & 7) + 1;
    f->through = (vt >> 23 & 1) != 0;
    if (f->wt) { o = align_to(o, tsz[f->wt]); f->o_wt = o; o += tsz[f->wt] * f->nw; if (tsz[f->wt] > al) al = tsz[f->wt]; }
    if (f->tc) { o = align_to(o, tsz[f->tc]); f->o_tc = o; o += tsz[f->tc] * 2; if (tsz[f->tc] > al) al = tsz[f->tc]; }
    if (f->col) { o = align_to(o, csz[f->col]); f->o_col = o; o += csz[f->col]; if (csz[f->col] > al) al = csz[f->col]; }
    if (f->nrm) { o = align_to(o, tsz[f->nrm]); f->o_nrm = o; o += tsz[f->nrm] * 3; if (tsz[f->nrm] > al) al = tsz[f->nrm]; }
    if (f->pos) { o = align_to(o, tsz[f->pos]); f->o_pos = o; o += tsz[f->pos] * 3; if (tsz[f->pos] > al) al = tsz[f->pos]; }
    f->size = align_to(o, al);
}

static float rd_f(const uint8_t *b) { float f; memcpy(&f, b, 4); return f; }
static uint32_t rd_u16(const uint8_t *b) { return (uint32_t)b[0] | (uint32_t)b[1] << 8; }
static int32_t rd_s16(const uint8_t *b) { return (int16_t)rd_u16(b); }
static uint32_t rd_u32(const uint8_t *b) { return rd_u16(b) | rd_u16(b + 2) << 16; }

static void mul43(const float *m, const float *in, float *out)
{
    for (int k = 0; k < 3; k++) out[k] = m[k] * in[0] + m[3 + k] * in[1] + m[6 + k] * in[2] + m[9 + k];
}

/* One vertex as the game wrote it, before the transform: what a Bezier patch blends. */
typedef struct {
    float pos[3], u, v, c[4];
    float n[3];          /* the normal (0 without one) */
    float wt[8];         /* skinning weights (0 without them) */
} raw_vtx;

/* One copy of a vertex (a morphing vertex has several, one after the other). */
static void read_one(raster *r, const vfmt *f, const uint8_t *b, raw_vtx *out)
{
    float pos[3] = {0, 0, 0}, u = 0, v = 0;
    uint32_t col;
    switch (f->pos) {
    case 1: for (int i = 0; i < 3; i++) pos[i] = f->through ? (float)(int8_t)b[f->o_pos + i] : (float)(int8_t)b[f->o_pos + i] / 128.0f; break;
    case 2:
        for (int i = 0; i < 3; i++) pos[i] = f->through ? (float)rd_s16(b + f->o_pos + 2 * i) : (float)rd_s16(b + f->o_pos + 2 * i) / 32768.0f;
        if (f->through) pos[2] = (float)rd_u16(b + f->o_pos + 4);
        break;
    case 3: for (int i = 0; i < 3; i++) pos[i] = rd_f(b + f->o_pos + 4 * i); break;
    default: break;
    }
    switch (f->tc) {
    case 1: u = b[f->o_tc]; v = b[f->o_tc + 1]; if (!f->through) { u /= 128.0f; v /= 128.0f; } break;
    case 2: u = (float)rd_u16(b + f->o_tc); v = (float)rd_u16(b + f->o_tc + 2); if (!f->through) { u /= 32768.0f; v /= 32768.0f; } break;
    case 3: u = rd_f(b + f->o_tc); v = rd_f(b + f->o_tc + 4); break;
    default: break;
    }
    memset(out->n, 0, sizeof out->n);
    switch (f->nrm) {
    case 1: for (int i = 0; i < 3; i++) out->n[i] = (float)(int8_t)b[f->o_nrm + i] / 127.0f; break;
    case 2: for (int i = 0; i < 3; i++) out->n[i] = (float)rd_s16(b + f->o_nrm + 2 * i) / 32767.0f; break;
    case 3: for (int i = 0; i < 3; i++) out->n[i] = rd_f(b + f->o_nrm + 4 * i); break;
    default: break;
    }
    switch (f->col) {
    case 4: col = c5650(rd_u16(b + f->o_col)); break;
    case 5: col = c5551(rd_u16(b + f->o_col)); break;
    case 6: col = c4444(rd_u16(b + f->o_col)); break;
    case 7: col = rd_u32(b + f->o_col); break;
    default: col = (r->reg[0x55] & 0xFFFFFF) | (r->reg[0x58] & 0xFF) << 24; break;   /* the material colour */
    }
    for (int i = 0; i < 4; i++) out->c[i] = (float)(col >> (8 * i) & 0xFF);
    memcpy(out->pos, pos, sizeof pos);
    out->u = u;
    out->v = v;
    /* weights as texture coordinates are scaled: 8-bit /128, 16-bit /32768, float as is */
    memset(out->wt, 0, sizeof out->wt);
    for (int i = 0; f->wt && i < f->nw; i++)
        out->wt[i] = f->wt == 1 ? (float)b[f->o_wt + i] / 128.0f
                   : f->wt == 2 ? (float)rd_u16(b + f->o_wt + 2 * i) / 32768.0f : rd_f(b + f->o_wt + 4 * i);
}

static void raw_scale_add(raw_vtx *o, const raw_vtx *a, float w)
{
    for (int k = 0; k < 3; k++) o->pos[k] += w * a->pos[k];
    for (int k = 0; k < 3; k++) o->n[k] += w * a->n[k];
    for (int k = 0; k < 4; k++) o->c[k] += w * a->c[k];
    for (int k = 0; k < 8; k++) o->wt[k] += w * a->wt[k];
    o->u += w * a->u;
    o->v += w * a->v;
}

/* A vertex as the transform takes it. Morphing (vertex type bits 18-20: n copies of each vertex,
   one after the other): the copies weighted by MORPH_WEIGHT 0x2C + k (sceGuMorphWeight) and summed,
   every attribute. Skinning (weights in bits 9-10, their count in 14-16): the position and the
   normal through each bone matrix (BONE_MATRIX 0x2A/0x2B, sceGuBoneMatrix: 8 matrices of 4x3),
   weighted by the vertex's weights and summed, before the world matrix. */
static void read_raw(raster *r, const vfmt *f, const uint8_t *b, raw_vtx *out)
{
    read_one(r, f, b, out);
    if (f->nm > 1) {
        raw_vtx m, sum;
        memset(&sum, 0, sizeof sum);
        raw_scale_add(&sum, out, ge_float(r->reg[0x2C]));
        for (int k = 1; k < f->nm; k++) {
            read_one(r, f, b + k * f->size, &m);
            raw_scale_add(&sum, &m, ge_float(r->reg[0x2C + k]));
        }
        *out = sum;
    }
    if (f->wt && !f->through) {
        float pos[3] = {0, 0, 0}, n[3] = {0, 0, 0}, t[3];
        for (int i = 0; i < f->nw; i++) {
            float w = out->wt[i];
            if (w == 0.0f) continue;
            for (int k = 0; k < 3; k++)
                t[k] = r->bone[i][k] * out->pos[0] + r->bone[i][3 + k] * out->pos[1] + r->bone[i][6 + k] * out->pos[2] + r->bone[i][9 + k];
            for (int k = 0; k < 3; k++) pos[k] += w * t[k];
            for (int k = 0; k < 3; k++)
                t[k] = r->bone[i][k] * out->n[0] + r->bone[i][3 + k] * out->n[1] + r->bone[i][6 + k] * out->n[2];
            for (int k = 0; k < 3; k++) n[k] += w * t[k];
        }
        memcpy(out->pos, pos, sizeof pos);
        memcpy(out->n, n, sizeof n);
    }
}

static void rgb_of(uint32_t c, float *o)
{
    for (int i = 0; i < 3; i++) o[i] = (float)(c >> (8 * i) & 0xFF) / 255.0f;
}

static float dot3(const float *a, const float *b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

static void norm3(float *v)
{
    float l = sqrtf(dot3(v, v));
    if (l > 1e-12f) for (int i = 0; i < 3; i++) v[i] /= l;
}

/* A 4x3 matrix's 3x3 part times v (no translation). */
static void rot43(const float *m, const float *in, float *out)
{
    for (int k = 0; k < 3; k++) out[k] = m[k] * in[0] + m[3 + k] * in[1] + m[6 + k] * in[2];
}

/* Lighting, per vertex, as the gu library sets it up (command numbers and argument packing from
   pspsdk's gu sources: sceGuLight, sceGuLightAtt, sceGuLightColor, sceGuLightSpot,
   sceGuColorMaterial, sceGuMaterial, sceGuModelColor, sceGuAmbient, sceGuSpecular,
   sceGuLightMode) and the fixed-function lighting those calls model: emissive (0x54) + global
   ambient (0x5C, alpha 0x5D) x material ambient (0x55, alpha 0x58) + for each light enabled
   (0x18-0x1B): attenuation x (its ambient x material ambient + its diffuse x material diffuse x
   N.L + its specular x material specular x (N.H)^power when N.L > 0), each term only for the kinds
   that name it (pspgu.h's components are a mask: GU_AMBIENT 1, GU_DIFFUSE 2, GU_SPECULAR 4; kind 0
   is GU_AMBIENT_AND_DIFFUSE, 1 GU_DIFFUSE_AND_SPECULAR, 2 GU_UNKNOWN_LIGHT_COMPONENT). The game's
   light is kind 1 with an ambient colour of 0x303030: added, it lifted every lit primitive by 19%. MATERIAL_COLOR (0x53) bits 0-2
   take ambient, diffuse and specular from the vertex colour (the material ambient colour when the
   vertex has none). LIGHT_TYPE (0x5F + i) is (type << 8) | kind: type 0 directional (the position
   is the direction towards the light), 1 point, 2 spot; kind 0 ambient and diffuse, 1 diffuse and
   specular, 2 powered diffuse (N.L to the specular power). Lights are given in world space and
   lit here in view space (so the viewer is at the origin), the normal through the world and view
   matrices, flipped by NORMAL_REVERSE (0x51). Specular is added to the colour before texturing,
   also with LIGHT_MODE 1 (separate specular), which adds it after: the same where nothing is
   textured; LIGHT_MODE 1 keeps it apart (sc), for the fragment to add after the texture. */
static void light(raster *r, const raw_vtx *in, const float *vp, float *c, float *sc)
{
    float sp[3] = {0, 0, 0};
    bool sep = (r->reg[0x5E] & 1) != 0;
    float vc[3], amb[3], dif[3], spe[3], emi[3], ga[3], out[3], nw[3], n[3];
    uint32_t mc = r->reg[0x53] & 7;
    float va = in->c[3] / 255.0f, ma = mc & 1 ? va : (float)(r->reg[0x58] & 0xFF) / 255.0f;
    float alpha = ma * (float)(r->reg[0x5D] & 0xFF) / 255.0f;
    float power = ge_float(r->reg[0x5B]);
    for (int i = 0; i < 3; i++) vc[i] = in->c[i] / 255.0f;
    rgb_of(r->reg[0x55], amb);
    rgb_of(r->reg[0x56], dif);
    rgb_of(r->reg[0x57], spe);
    rgb_of(r->reg[0x54], emi);
    rgb_of(r->reg[0x5C], ga);
    if (mc & 1) memcpy(amb, vc, sizeof amb);
    if (mc & 2) memcpy(dif, vc, sizeof dif);
    if (mc & 4) memcpy(spe, vc, sizeof spe);
    rot43(r->world, in->n, nw);
    rot43(r->view, nw, n);
    norm3(n);
    if (r->reg[0x51] & 1) for (int i = 0; i < 3; i++) n[i] = -n[i];
    for (int i = 0; i < 3; i++) out[i] = emi[i] + ga[i] * amb[i];
    for (int l = 0; l < 4; l++) {
        uint32_t t = r->reg[0x5F + l];
        int type = (int)(t >> 8 & 3), kind = (int)(t & 3);
        float pos[3], L[3], la[3], ld[3], ls[3], att = 1.0f, nl;
        if (!(r->reg[0x18 + l] & 1)) continue;
        for (int i = 0; i < 3; i++) pos[i] = ge_float(r->reg[0x63 + 3 * l + i]);
        rgb_of(r->reg[0x8F + 3 * l], la);
        rgb_of(r->reg[0x90 + 3 * l], ld);
        rgb_of(r->reg[0x91 + 3 * l], ls);
        if (type == 0) {
            rot43(r->view, pos, L);
        } else {
            float pv[3], d;
            mul43(r->view, pos, pv);
            for (int i = 0; i < 3; i++) L[i] = pv[i] - vp[i];
            d = sqrtf(dot3(L, L));
            {
                float k0 = ge_float(r->reg[0x7B + 3 * l]), k1 = ge_float(r->reg[0x7C + 3 * l]), k2 = ge_float(r->reg[0x7D + 3 * l]);
                float den = k0 + k1 * d + k2 * d * d;
                att = den > 1e-6f ? 1.0f / den : 1.0f;
            }
            if (type == 2) {
                float dir[3], dw[3], sl[3], cut = ge_float(r->reg[0x8B + l]), sd;
                for (int i = 0; i < 3; i++) dw[i] = ge_float(r->reg[0x6F + 3 * l + i]);
                rot43(r->view, dw, dir);
                norm3(dir);
                for (int i = 0; i < 3; i++) sl[i] = -L[i];
                norm3(sl);
                sd = dot3(sl, dir);
                raster_warn(r, W_LIGHTING, "spot lights (the cut-off taken as a cosine)");
                att *= sd >= cut ? powf(sd > 0 ? sd : 0, ge_float(r->reg[0x87 + l])) : 0.0f;
            }
        }
        norm3(L);
        nl = dot3(n, L);
        if (nl < 0) nl = 0;
        if (kind == 2) nl = powf(nl, power);
        for (int i = 0; i < 3; i++) out[i] += att * ((kind == 0 ? la[i] * amb[i] : 0.0f) + ld[i] * dif[i] * nl);
        if (kind == 1 && nl > 0) {
            float h[3], e[3], nh;
            for (int i = 0; i < 3; i++) e[i] = -vp[i];
            norm3(e);
            for (int i = 0; i < 3; i++) h[i] = L[i] + e[i];
            norm3(h);
            nh = dot3(n, h);
            nh = nh > 0 ? powf(nh, power) : (power == 0.0f ? 1.0f : 0.0f);
            for (int i = 0; i < 3; i++) (sep ? sp : out)[i] += att * ls[i] * spe[i] * nh;
        }
    }
    for (int i = 0; i < 3; i++) c[i] = (out[i] > 1.0f ? 1.0f : out[i] < 0.0f ? 0.0f : out[i]) * 255.0f;
    c[3] = (alpha > 1.0f ? 1.0f : alpha) * 255.0f;
    for (int i = 0; i < 3; i++) sc[i] = (sp[i] > 1.0f ? 1.0f : sp[i]) * 255.0f;
}

/* Takes a vertex to screen space (x, y, z, w), texture coordinates to texels. */
static void project(raster *r, const vfmt *f, const raw_vtx *in, int tex_w, int tex_h, vtx *out)
{
    const float *pos = in->pos;
    float u = in->u, v = in->v;
    memcpy(out->c, in->c, sizeof out->c);
    out->s[0] = out->s[1] = out->s[2] = 0.0f;
    out->fog = 1.0f;
    if (f->through) {
        out->x = pos[0];
        out->y = pos[1];
        out->z = pos[2];
        out->w = 1.0f;
        out->u = u;
        out->v = v;
        return;
    }
    {
        float wp[3], vp[3], clip[4];
        mul43(r->world, pos, wp);
        mul43(r->view, wp, vp);
        if (r->reg[0x17] & 1) light(r, in, vp, out->c, out->s);
        for (int k = 0; k < 4; k++) clip[k] = r->proj[k] * vp[0] + r->proj[4 + k] * vp[1] + r->proj[8 + k] * vp[2] + r->proj[12 + k];
        out->w = clip[3];
        if (fabsf(clip[3]) < 1e-6f) clip[3] = 1e-6f;
        out->x = clip[0] / clip[3] * ge_float(r->reg[0x42]) + ge_float(r->reg[0x45]) - (float)(r->reg[0x4C] & 0xFFFF) / 16.0f;
        out->y = clip[1] / clip[3] * ge_float(r->reg[0x43]) + ge_float(r->reg[0x46]) - (float)(r->reg[0x4D] & 0xFFFF) / 16.0f;
        out->z = clip[2] / clip[3] * ge_float(r->reg[0x44]) + ge_float(r->reg[0x47]);
        out->u = (u * ge_float(r->reg[0x48]) + ge_float(r->reg[0x4A])) * (float)tex_w;
        out->v = (v * ge_float(r->reg[0x49]) + ge_float(r->reg[0x4B])) * (float)tex_h;
        /* fog (sceGuFog: FOG1 0xCD = far, FOG2 0xCE = 1 / (far - near), colour 0xCF): the share of
           the vertex's own colour, (far + z) x FOG2 in view space, where z is negative in front of
           the eye (the gu's matrices look down -z), clamped to 0-1: 1 at near and closer, 0 at far
           and beyond. The linear fog those two registers describe; untested against hardware. */
        if (r->reg[0x1F] & 1) {
            float fz = (ge_float(r->reg[0xCD]) + vp[2]) * ge_float(r->reg[0xCE]);
            out->fog = fz < 0.0f ? 0.0f : fz > 1.0f ? 1.0f : fz;
        }
        /* texture map modes (sceGuTexMapMode, TEX_MAP_MODE 0xC0 bits 0-1; sceGuTexProjMapMode, bits
           8-9). Projection (1): the texture matrix (TGEN 0x40/0x41, sceGuSetMatrix(GU_TEXTURE), 4x3)
           times the model position (0), the texture coordinates (1), the normal normalised (2) or as
           given (3), divided by its third component. Environment map (2): u and v from the normal in
           view space against the directions of the two lights TEX_SHADE_MAPPING 0xC1 names (bits 0-1,
           8-9), each dot product taken from -1..1 to 0..1. The registers are the SDK's; how the
           hardware scales the result isn't documented, so both still warn (setup). */
        if ((r->reg[0xC0] & 3) == 1) {
            float src[3], t[3], q;
            switch (r->reg[0xC0] >> 8 & 3) {
            case 0: memcpy(src, pos, sizeof src); break;
            case 1: src[0] = u; src[1] = v; src[2] = 0.0f; break;
            case 2: memcpy(src, in->n, sizeof src); norm3(src); break;
            default: memcpy(src, in->n, sizeof src); break;
            }
            mul43(r->tgen, src, t);
            q = t[2] > 1e-6f || t[2] < -1e-6f ? t[2] : 1.0f;
            out->u = t[0] / q * (float)tex_w;
            out->v = t[1] / q * (float)tex_h;
        } else if ((r->reg[0xC0] & 3) == 2) {
            float wn[3], vn[3], l[3];
            int lu = (int)(r->reg[0xC1] & 3), lv = (int)(r->reg[0xC1] >> 8 & 3);
            rot43(r->world, in->n, wn);
            rot43(r->view, wn, vn);
            norm3(vn);
            for (int k = 0; k < 3; k++) l[k] = ge_float(r->reg[0x63 + 3 * lu + k]);
            norm3(l);
            out->u = (1.0f + dot3(vn, l)) * 0.5f * (float)tex_w;
            for (int k = 0; k < 3; k++) l[k] = ge_float(r->reg[0x63 + 3 * lv + k]);
            norm3(l);
            out->v = (1.0f + dot3(vn, l)) * 0.5f * (float)tex_h;
        }
    }
}

static void read_vertex(raster *r, const vfmt *f, const uint8_t *b, int tex_w, int tex_h, vtx *out)
{
    raw_vtx w;
    read_raw(r, f, b, &w);
    project(r, f, &w, tex_w, tex_h, out);
}

/* ---- the drawing context of one primitive ---- */

typedef struct {
    raster *r;
    uint8_t *fb;                      /* host pointer to the framebuffer, rows of fbw pixels */
    int fbw, fbfmt, fbbpp;
    uint8_t *zb;
    int zbw;
    int sx0, sy0, sx1, sy1;           /* scissor, inclusive */
    bool clear;                       /* clear mode */
    uint32_t clear_flags;
    /* texture */
    bool tex;
    const uint8_t *tbase;
    int tw, th, tbw, tfmt, tswz;
    uint32_t tbpp, tstride;           /* bits per texel, bytes per row */
    bool linear, clamp_u, clamp_v;
    int clutfmt, clutshift, clutmask, clutstart;
    int tfx;
    bool tcc, dbl;
    bool sep;           /* lit with separate specular (LIGHT_MODE 1): vtx.s is added after the texture */
    uint32_t env;
    /* tests and blending */
    bool atest, ztest, zwrite, blend;
    int afunc, aref, amask, zfunc;
    int bsrc, bdst, bop;
    uint32_t bfa, bfb;
    uint32_t cmask, amaskw;
    bool need_dst;                    /* blending, a write mask or the stencil reads the framebuffer */
    bool ste;                         /* stencil test: the framebuffer's alpha bits are the stencil */
    int sfunc, sref, smask, sbits;    /* test, reference, mask, stencil bits (8, 4, 1, 0) */
    int sop[3];                       /* on stencil fail, depth fail, both pass */
    bool fog;                         /* fog (vtx.fog), towards fogc */
    uint32_t fogc;
    bool ctest;                       /* colour test: (rgb & cmsk) func (cref & cmsk), func NEVER, ALWAYS, EQUAL, NOTEQUAL */
    int cfunc;
    uint32_t cref, cmsk;
    bool lop;                         /* logic operation lopv (pspgu.h GU_CLEAR .. GU_SET) of fragment and framebuffer */
    int lopv;
    bool flat;
    int s;                            /* 1 for VRAM, the scale for a shadow */
    float tuv;                        /* texture coordinates times this in a shadow (2: a font sheet's copy) */
    const uint32_t *pal;              /* the palette as 4- and 8-bit indices see it */
    const uint8_t *clut;              /* the loaded CLUT (16- and 32-bit indices) */
    int snap;                         /* queued: which palette copy (-1: none) */
    int band_n, band_i;               /* drawing only rows (y >> BAND_SHIFT) % band_n == band_i */
    int band_x2;                      /* 1 in a 2x text layer: its rows 2y and 2y + 1 are the band's row y */
    raster_hd *lay;                   /* a text job's layer (queued text, see run_jobs) */
    uint64_t npix;                    /* pixels written */
    uint8_t *own;                     /* drawing over a text layer: its mask (ownw x ownh), cleared where a pixel changes */
    int ownw, ownh;
    uint8_t own_gen;                  /* this list's mark (hd_gen) */
    uint8_t *own_px;                  /* the layer's 2x pixels, (2 ownw) x (2 ownh) in the target's format */
} ctx;

/* The first row at or after y that this context draws (bands of rows, see raster_flush). */
/* Bands of 8 rows: 34 in a 272-row picture, so 12 threads share them within a third of a band
   each (16-row bands left some threads two bands and others one; 2026-12-06 on 12 threads). */
#define BAND_SHIFT 3

static int band_next(const ctx *x, int y)
{
    int b, k;
    if (x->band_n <= 1) return y;
    b = y >> (BAND_SHIFT + x->band_x2);
    k = b % x->band_n;
    if (k == x->band_i) return y;
    b += (x->band_i - k + x->band_n) % x->band_n;
    return b << (BAND_SHIFT + x->band_x2);
}

static bool band_owns(const ctx *x, int y) { return x->band_n <= 1 || (y >> (BAND_SHIFT + x->band_x2)) % x->band_n == x->band_i; }

static bool test(int func, int a, int b)
{
    switch (func) {
    case 0: return false;
    case 1: return true;
    case 2: return a == b;
    case 3: return a != b;
    case 4: return a < b;
    case 5: return a <= b;
    case 6: return a > b;
    default: return a >= b;
    }
}

static uint32_t clut_color(const ctx *x, uint32_t index)
{
    uint32_t i = ((index >> x->clutshift) & (uint32_t)x->clutmask) | (uint32_t)x->clutstart << 4;
    const uint8_t *c = x->clut;
    if (x->clutfmt == 3) { i &= 255; return rd_u32(c + 4 * i); }
    i &= 511;
    return from_fmt(rd_u16(c + 2 * i), x->clutfmt);
}

/* What a specialised triangle loop knows of the state (draw_triangle). With K_HOT the checks it
   fixes fold away at compile time; k = 0 is the general case, every check made at run time. The same
   operations in the same order either way, so the pixels are the same. */
enum {
    K_HOT = 1,          /* textured (a 4- or 8-bit palette, or RGB565 with K_T565), modulated (tfx 0) with the texture's
                           alpha, not doubled, the separate specular added (zero without LIGHT_MODE 1:
                           the same pixels), the stencil test, not clear mode, blending (add), an 8888
                           target without write masks, no fog, colour test or logic op: most of the
                           pixels of the field and battle scenes (newgame route, 2026-12-07) */
    K_PAL8 = 2,         /* with K_HOT: 8-bit palette indices; without, 4-bit */
    K_BLEND_ALPHA = 4,  /* with K_HOT: alpha, 1 - alpha; with neither blend flag, FIX A, FIX B */
    K_PLAIN = 8,        /* with K_HOT: the texture isn't swizzled */
    K_BLEND_AFIX = 16,  /* with K_HOT: alpha, FIX B (the battle effects' glows, 2026-12-09) */
    K_LIN = 32,         /* with K_HOT: bilinear filtering; without, nearest */
    K_Z = 64,           /* with K_HOT: the depth test */
    K_NOATEST = 128,    /* with K_HOT: no alpha test */
    K_T565 = 256,       /* with K_HOT: a 16-bit RGB565 texture, not a palette (the Mist cave's walls and
                           floors: 99% of the general loop's pixels on the mist route, 2026-12-09) */
    K_NOTEX = 512,      /* with K_HOT: no texture, the alpha and stencil tests each on or off, no depth test
                           (flat_state: the night's tint, the battle-start glass; 2027-01-02) */
    K_NOBLEND = 1024,   /* with K_NOTEX: no blending */
    K_T8888 = 2048      /* with K_HOT | K_PLAIN, for sampling only: 32-bit texels (sprite_copy_565) */
};

/* One texel, (tx, ty) already wrapped or clamped. */
PIXEL_FN uint32_t texel_k(const ctx *x, int tx, int ty, unsigned k)
{
    const bool hot = (k & K_HOT) != 0;
    const uint32_t tbpp = hot ? ((k & K_T8888) ? 32u : (k & K_T565) ? 16u : (k & K_PAL8) ? 8u : 4u) : x->tbpp;
    const int tfmt = hot ? ((k & K_T8888) ? 3 : (k & K_T565) ? 0 : (k & K_PAL8) ? 5 : 4) : x->tfmt;
    uint32_t bx = (uint32_t)tx * tbpp / 8, stride = x->tstride, off;
    const uint8_t *p;
    if (hot ? !(k & K_PLAIN) : x->tswz) {
        uint32_t blk = ((uint32_t)ty / 8) * (stride / 16) + bx / 16;
        off = blk * 128 + ((uint32_t)ty % 8) * 16 + bx % 16;
    } else {
        off = (uint32_t)ty * stride + bx;
    }
    p = x->tbase + off;
    switch (tfmt) {
    case 0: return c5650(rd_u16(p));
    case 1: return c5551(rd_u16(p));
    case 2: return c4444(rd_u16(p));
    case 3: return rd_u32(p);
    case 4: return x->pal[(tx & 1) ? *p >> 4 : *p & 15u];
    case 5: return x->pal[*p];
    case 6: return clut_color(x, rd_u16(p));
    default: return clut_color(x, rd_u32(p));
    }
}

PIXEL_FN uint32_t texel(const ctx *x, int tx, int ty) { return texel_k(x, tx, ty, 0); }

static int wrap(int t, int n, bool clamp)
{
    if (clamp) return t < 0 ? 0 : t >= n ? n - 1 : t;
    return t & (n - 1);   /* sizes are powers of two */
}

/* floorf for texture coordinates (well inside int range), without the library call */
static int ifloor(float f)
{
    int i = (int)f;
    return (float)i > f ? i - 1 : i;
}

PIXEL_FN uint32_t sample_k(const ctx *x, float u, float v, unsigned k)
{
    if ((k & K_HOT) ? !(k & K_LIN) : !x->linear) {
        int tx = ifloor(u), ty = ifloor(v);
        return texel_k(x, wrap(tx, x->tw, x->clamp_u), wrap(ty, x->th, x->clamp_v), k);
    }
    {
        float fu = u - 0.5f, fv = v - 0.5f;
        int tx = ifloor(fu), ty = ifloor(fv);
        float ax = fu - (float)tx, ay = fv - (float)ty;
        uint32_t t00 = texel_k(x, wrap(tx, x->tw, x->clamp_u), wrap(ty, x->th, x->clamp_v), k);
        uint32_t t10 = texel_k(x, wrap(tx + 1, x->tw, x->clamp_u), wrap(ty, x->th, x->clamp_v), k);
        uint32_t t01 = texel_k(x, wrap(tx, x->tw, x->clamp_u), wrap(ty + 1, x->th, x->clamp_v), k);
        uint32_t t11 = texel_k(x, wrap(tx + 1, x->tw, x->clamp_u), wrap(ty + 1, x->th, x->clamp_v), k);
#if RW_SSE2
        /* the four channels at once: each lane does the scalar code's operations in its order, so
           the result is the same to the bit (the sum stays within 0..255.5, so truncating and
           packing with saturation give what the cast gives) */
        {
            const __m128i zero = _mm_setzero_si128();
            const __m128 vax = _mm_set1_ps(ax), vay = _mm_set1_ps(ay);
            __m128 a = _mm_cvtepi32_ps(_mm_unpacklo_epi16(_mm_unpacklo_epi8(_mm_cvtsi32_si128((int)t00), zero), zero));
            __m128 b = _mm_cvtepi32_ps(_mm_unpacklo_epi16(_mm_unpacklo_epi8(_mm_cvtsi32_si128((int)t10), zero), zero));
            __m128 c = _mm_cvtepi32_ps(_mm_unpacklo_epi16(_mm_unpacklo_epi8(_mm_cvtsi32_si128((int)t01), zero), zero));
            __m128 d = _mm_cvtepi32_ps(_mm_unpacklo_epi16(_mm_unpacklo_epi8(_mm_cvtsi32_si128((int)t11), zero), zero));
            __m128 top = _mm_add_ps(a, _mm_mul_ps(_mm_sub_ps(b, a), vax));
            __m128 bot = _mm_add_ps(c, _mm_mul_ps(_mm_sub_ps(d, c), vax));
            __m128 r = _mm_add_ps(_mm_add_ps(top, _mm_mul_ps(_mm_sub_ps(bot, top), vay)), _mm_set1_ps(0.5f));
            __m128i i = _mm_cvttps_epi32(r);
            i = _mm_packs_epi32(i, i);
            return (uint32_t)_mm_cvtsi128_si32(_mm_packus_epi16(i, i));
        }
#else
        uint32_t out = 0;
        for (int i = 0; i < 4; i++) {
            float a = (float)(t00 >> (8 * i) & 0xFF), b = (float)(t10 >> (8 * i) & 0xFF);
            float c = (float)(t01 >> (8 * i) & 0xFF), d = (float)(t11 >> (8 * i) & 0xFF);
            float top = a + (b - a) * ax, bot = c + (d - c) * ax;
            out |= (uint32_t)(top + (bot - top) * ay + 0.5f) << (8 * i);
        }
        return out;
#endif
    }
}

static int clamp255(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

static uint32_t blend_factor(const ctx *x, int f, uint32_t src, uint32_t dst, bool is_src, int ch)
{
    int sa = (int)(src >> 24), da = (int)(dst >> 24);
    int other = (int)((is_src ? dst : src) >> (8 * ch) & 0xFF);
    switch (f) {
    case 0: return (uint32_t)other;
    case 1: return (uint32_t)(255 - other);
    case 2: return (uint32_t)sa;
    case 3: return (uint32_t)(255 - sa);
    case 4: return (uint32_t)da;
    case 5: return (uint32_t)(255 - da);
    case 6: return (uint32_t)clamp255(2 * sa);
    case 7: return (uint32_t)clamp255(255 - 2 * sa);
    case 8: return (uint32_t)clamp255(2 * da);
    case 9: return (uint32_t)clamp255(255 - 2 * da);
    default: return (is_src ? x->bfa : x->bfb) >> (8 * ch) & 0xFF;
    }
}

/* v / 255 rounded down, for v from 0 to 65535 (checked for every value) */
static uint32_t div255(uint32_t v) { return (v * 0x8081u) >> 23; }

static uint16_t depth(float z) { return (uint16_t)(z < 0.0f ? 0 : z > 65535.0f ? 65535 : (int)z); }

/* The stencil in a pixel (RGBA8): its alpha at the target's own precision. */
static int stencil_of(const ctx *x, uint32_t px) { return x->sbits ? (int)(px >> 24) >> (8 - x->sbits) : 0; }

/* A stencil value back as an 8-bit alpha (to_fmt keeps its top bits). */
static uint32_t stencil_alpha(const ctx *x, int st)
{
    switch (x->sbits) {
    case 8: return (uint32_t)st;
    case 4: return (uint32_t)st * 0x11u;
    case 1: return st ? 0xFFu : 0;
    default: return 0xFFu;
    }
}

/* KEEP 0, ZERO 1, REPLACE 2, INVERT 3, INCR 4, DECR 5 (pspgu.h); INCR and DECR saturate */
static int stencil_op(const ctx *x, int op, int st)
{
    int max = (1 << x->sbits) - 1;
    switch (op) {
    case 1: return 0;
    case 2: return x->sref & max;
    case 3: return ~st & max;
    case 4: return st < max ? st + 1 : max;
    case 5: return st > 0 ? st - 1 : 0;
    default: return st;
    }
}

/* A fragment that failed the stencil or depth test: only the stencil (alpha) may change. */
/* sceGuLogicalOp's 16 operations, in pspgu.h's order (GU_CLEAR, GU_AND, GU_AND_REVERSE, GU_COPY,
   GU_AND_INVERTED, GU_NOOP, GU_XOR, GU_OR, GU_NOR, GU_EQUIV, GU_INVERTED, GU_OR_REVERSE,
   GU_COPY_INVERTED, GU_OR_INVERTED, GU_NAND, GU_SET), s the fragment and d the framebuffer, the
   names' usual meaning (REVERSE: s with not d; INVERTED: not s with d). On the 8888 values: a
   16-bit target keeps the top bits of each, where the same operation was done. */
static uint32_t logic_op(int op, uint32_t s, uint32_t d)
{
    switch (op) {
    case 0: return 0;
    case 1: return s & d;
    case 2: return s & ~d;
    case 3: return s;
    case 4: return ~s & d;
    case 5: return d;
    case 6: return s ^ d;
    case 7: return s | d;
    case 8: return ~(s | d);
    case 9: return ~(s ^ d);
    case 10: return ~d;
    case 11: return s | ~d;
    case 12: return ~s;
    case 13: return ~s | d;
    case 14: return ~(s & d);
    default: return 0xFFFFFFFFu;
    }
}

static void stencil_only(const ctx *x, uint8_t *fp, uint32_t dst, int op, int st)
{
    int ns = stencil_op(x, op, st);
    uint32_t out, pix;
    if (ns == st || !x->sbits) return;
    out = (dst & 0xFFFFFFu) | stencil_alpha(x, ns) << 24;
    out = (out & 0xFFFFFFu) | (((out >> 24) & ~x->amaskw & 0xFF) | ((dst >> 24) & x->amaskw)) << 24;
    pix = to_fmt(out, x->fbfmt);
    fp[0] = (uint8_t)pix;
    fp[1] = (uint8_t)(pix >> 8);
    if (x->fbbpp == 4) { fp[2] = (uint8_t)(pix >> 16); fp[3] = (uint8_t)(pix >> 24); }
}

/* The blending of colour col over dst (RGBA8), alpha left as col's: the GE's equation for the
   context (b_*: fragment_k's shortcuts). */
PIXEL_FN uint32_t blend_px(const ctx *x, const int *col, uint32_t dst, bool b_alpha, bool b_afix, bool b_fix, bool b_any)
{
    uint32_t out;
    {
        uint32_t src = (uint32_t)col[0] | (uint32_t)col[1] << 8 | (uint32_t)col[2] << 16 | (uint32_t)col[3] << 24;
        if (b_alpha) {   /* the usual one: alpha, 1 - alpha, add */
            int sa = col[3];
            out = (uint32_t)col[3] << 24;
            for (int i = 0; i < 3; i++)
                out |= div255((uint32_t)(col[i] * sa + (int)(dst >> (8 * i) & 0xFF) * (255 - sa))) << (8 * i);
        } else if (b_afix) {   /* alpha, FIX B, add: as the general case below computes it */
            int sa = col[3];
            out = (uint32_t)col[3] << 24;
            for (int i = 0; i < 3; i++)
                out |= (uint32_t)clamp255((col[i] * sa + (int)(dst >> (8 * i) & 0xFF) * (int)(x->bfb >> (8 * i) & 0xFF)) / 255) << (8 * i);
        } else if (b_fix) {   /* FIX A, FIX B, add */
            out = (uint32_t)col[3] << 24;
            for (int i = 0; i < 3; i++)
                out |= (uint32_t)clamp255((int)((uint32_t)(col[i] * (int)(x->bfa >> (8 * i) & 0xFF) + (int)(dst >> (8 * i) & 0xFF) * (int)(x->bfb >> (8 * i) & 0xFF)) / 255u)) << (8 * i);
        } else if (b_any) {
            out = (uint32_t)col[3] << 24;
            for (int i = 0; i < 3; i++) {
                int s = (int)(src >> (8 * i) & 0xFF), d = (int)(dst >> (8 * i) & 0xFF), o;
                int fa = (int)blend_factor(x, x->bsrc, src, dst, true, i), fb = (int)blend_factor(x, x->bdst, src, dst, false, i);
                switch (x->bop) {
                case 0: o = (s * fa + d * fb) / 255; break;
                case 1: o = (s * fa - d * fb) / 255; break;
                case 2: o = (d * fb - s * fa) / 255; break;
                case 3: o = s < d ? s : d; break;
                case 4: o = s > d ? s : d; break;
                default: o = s > d ? s - d : d - s; break;
                }
                out |= (uint32_t)clamp255(o) << (8 * i);
            }
        } else {
            out = src;
        }
    }
    return out;
}

/* One fragment: colour in (0-255), texture coordinates, depth, fog (256 none, 0 all fog colour);
   k as for texel_k. */
PIXEL_FN void fragment_k(ctx *x, int px, int py, const int *in, const int *sp, float u, float v, float z, int fg, unsigned k)
{
    const bool hot = (k & K_HOT) != 0;
    const bool clear = !hot && x->clear, tex = hot || x->tex, dbl = !hot && x->dbl, tcc = hot || x->tcc;
    const bool atest = hot ? !(k & K_NOATEST) : x->atest, ste = hot || x->ste, ztest = hot ? (k & K_Z) != 0 : x->ztest;
    const int tfx = hot ? 0 : x->tfx, fbfmt = hot ? 3 : x->fbfmt, fbbpp = hot ? 4 : x->fbbpp;
    const bool b_alpha = hot ? (k & K_BLEND_ALPHA) != 0 : x->blend && x->bsrc == 2 && x->bdst == 3 && x->bop == 0;
    const bool b_afix = hot ? (k & K_BLEND_AFIX) != 0 : x->blend && x->bsrc == 2 && x->bdst == 10 && x->bop == 0;
    const bool b_fix = hot ? !(k & (K_BLEND_ALPHA | K_BLEND_AFIX)) : x->blend && x->bsrc == 10 && x->bdst == 10 && x->bop == 0;
    const bool b_any = !hot && x->blend, masks = !hot && (x->cmask | x->amaskw);
    uint8_t *fp = x->fb + ((size_t)py * (size_t)x->fbw + (size_t)px) * (size_t)fbbpp;
    uint32_t dst = 0, out;
    int col[4] = {in[0], in[1], in[2], in[3]};
    uint32_t wa = 0;   /* with the stencil test: the alpha written (the new stencil) */

    if (clear) {
        uint16_t zv = depth(z);
        uint32_t src = (uint32_t)col[0] | (uint32_t)col[1] << 8 | (uint32_t)col[2] << 16 | (uint32_t)col[3] << 24;
        out = (x->clear_flags & 3) == 3 ? 0 : from_fmt(fbbpp == 4 ? rd_u32(fp) : rd_u16(fp), fbfmt);
        if (x->clear_flags & 1) out = (out & 0xFF000000u) | (src & 0xFFFFFFu);
        if (x->clear_flags & 2) out = (out & 0xFFFFFFu) | (src & 0xFF000000u);
        if ((x->clear_flags & 4) && x->zb) {
            uint8_t *zp = x->zb + ((size_t)py * (size_t)x->zbw + (size_t)px) * 2;
            zp[0] = (uint8_t)zv; zp[1] = (uint8_t)(zv >> 8);
        }
        goto write;
    }

    if (tex) {
        uint32_t t = sample_k(x, u, v, k);
        int tc[4];
        for (int i = 0; i < 4; i++) tc[i] = (int)(t >> (8 * i) & 0xFF);
        switch (tfx) {
        case 0: for (int i = 0; i < 3; i++) col[i] = (int)div255((uint32_t)(col[i] * tc[i])); if (tcc) col[3] = (int)div255((uint32_t)(col[3] * tc[3])); break;
        case 1: if (tcc) for (int i = 0; i < 3; i++) col[i] = (col[i] * (255 - tc[3]) + tc[i] * tc[3]) / 255;
                else for (int i = 0; i < 3; i++) col[i] = tc[i];
                break;
        case 2: for (int i = 0; i < 3; i++) col[i] = (col[i] * (255 - tc[i]) + (int)(x->env >> (8 * i) & 0xFF) * tc[i]) / 255;
                if (tcc) col[3] = col[3] * tc[3] / 255;
                break;
        case 3: for (int i = 0; i < 3; i++) col[i] = tc[i]; if (tcc) col[3] = tc[3]; break;
        default: for (int i = 0; i < 3; i++) col[i] = clamp255(col[i] + tc[i]); if (tcc) col[3] = col[3] * tc[3] / 255; break;
        }
        if (dbl) for (int i = 0; i < 3; i++) col[i] = clamp255(col[i] * 2);
    }
    if (sp) for (int i = 0; i < 3; i++) col[i] = clamp255(col[i] + sp[i]);   /* separate specular, after the texture */

    if (!hot && x->ctest) {   /* the colour test (sceGuColorFunc): on the textured colour, before fog */
        uint32_t rgb = ((uint32_t)col[0] | (uint32_t)col[1] << 8 | (uint32_t)col[2] << 16) & x->cmsk;
        uint32_t ref = x->cref & x->cmsk;
        if (x->cfunc == 0 || (x->cfunc == 2 && rgb != ref) || (x->cfunc == 3 && rgb == ref)) return;
    }
    if (!hot && fg < 256)
        for (int i = 0; i < 3; i++) col[i] = (col[i] * fg + (int)(x->fogc >> (8 * i) & 0xFF) * (256 - fg) + 128) >> 8;

    if (atest && !test(x->afunc, col[3] & x->amask, x->aref & x->amask)) return;

    if (ste) {
        /* the stencil test: the stencil is the target's alpha bits (pspgu.h, sceGuStencilOp), the
           reference and the stored value both masked; a failed test or depth test still applies
           its operation to the stencil, and a passed one writes the stencil as the alpha */
        int st;
        dst = from_fmt(fbbpp == 4 ? rd_u32(fp) : rd_u16(fp), fbfmt);
        st = stencil_of(x, dst);
        if (!test(x->sfunc, x->sref & x->smask, st & x->smask)) { stencil_only(x, fp, dst, x->sop[0], st); return; }
        if (ztest && x->zb) {
            uint8_t *zp = x->zb + ((size_t)py * (size_t)x->zbw + (size_t)px) * 2;
            uint16_t zv = depth(z);
            if (!test(x->zfunc, zv, (int)rd_u16(zp))) { stencil_only(x, fp, dst, x->sop[1], st); return; }
            if (x->zwrite) { zp[0] = (uint8_t)zv; zp[1] = (uint8_t)(zv >> 8); }
        }
        wa = stencil_alpha(x, stencil_op(x, x->sop[2], st));
    } else {
        if (ztest && x->zb) {
            uint8_t *zp = x->zb + ((size_t)py * (size_t)x->zbw + (size_t)px) * 2;
            uint16_t zv = depth(z);
            if (!test(x->zfunc, zv, (int)rd_u16(zp))) return;
            if (x->zwrite) { zp[0] = (uint8_t)zv; zp[1] = (uint8_t)(zv >> 8); }
        }
        /* the framebuffer's pixel, read only once the tests passed and only when something uses it */
        if (x->need_dst) dst = from_fmt(fbbpp == 4 ? rd_u32(fp) : rd_u16(fp), fbfmt);
    }
    out = blend_px(x, col, dst, b_alpha, b_afix, b_fix, b_any);
    if (!hot && x->lop) out = logic_op(x->lopv, out, dst);
    /* The target's alpha is its stencil: with the test on it gets the stencil operation's result,
       with it off it keeps what it held (outside clear mode). The opening's scrolling text (stencil 1
       cleared into its box, a black full-screen sprite drawn with the test off, the text drawn where
       the stencil is 1) and the field menu's party panel showed only if the sprite left the stencil
       alone (USA, 2026-12-09). */
    if (ste) out = (out & 0xFFFFFFu) | wa << 24;
    else if (fbfmt != 0) out = (out & 0xFFFFFFu) | (dst & 0xFF000000u);
    /* write masks: a set bit keeps the old value */
    if (masks) {
        out = (out & ~x->cmask) | (dst & x->cmask);
        out = (out & 0xFFFFFFu) | (((out >> 24) & ~x->amaskw & 0xFF) | ((dst >> 24) & x->amaskw)) << 24;
    }

write:
    {
        uint32_t pix = to_fmt(out, fbfmt);
        /* the text there is drawn over: by anything that really draws (cleared, not blended, or any
           alpha), or changes the pixel. A fully transparent texel blended in (a cursor's corners)
           leaves it, but a background redrawn under the text each frame takes it back even where
           the value comes out the same, or the 2x text's faint edges would pile up frame on frame */
        uint8_t *o = x->own && py < x->ownh && px < x->ownw ? x->own + (size_t)py * (size_t)x->ownw + (size_t)px : NULL;
        if (o && *o && *o == x->own_gen && x->blend && !clear && !x->lop && x->own_px) {
            /* blended over text this list drew (a fade over the menu): blended into its 2x block too,
               which stays the text's */
            for (int sy = 0; sy < 2; sy++)
                for (int sx = 0; sx < 2; sx++) {
                    uint8_t *q = x->own_px + (((size_t)py * 2 + (size_t)sy) * (size_t)x->ownw * 2 + (size_t)px * 2 + (size_t)sx) * (size_t)fbbpp;
                    uint32_t d2 = from_fmt(fbbpp == 4 ? rd_u32(q) : rd_u16(q), fbfmt), o2 = blend_px(x, col, d2, b_alpha, b_afix, b_fix, b_any), p2;
                    if (ste) o2 = (o2 & 0xFFFFFFu) | wa << 24;
                    else if (fbfmt != 0) o2 = (o2 & 0xFFFFFFu) | (d2 & 0xFF000000u);
                    if (masks) {
                        o2 = (o2 & ~x->cmask) | (d2 & x->cmask);
                        o2 = (o2 & 0xFFFFFFu) | (((o2 >> 24) & ~x->amaskw & 0xFF) | ((d2 >> 24) & x->amaskw)) << 24;
                    }
                    p2 = to_fmt(o2, fbfmt);
                    q[0] = (uint8_t)p2;
                    q[1] = (uint8_t)(p2 >> 8);
                    if (fbbpp == 4) { q[2] = (uint8_t)(p2 >> 16); q[3] = (uint8_t)(p2 >> 24); }
                }
        } else if (o && (clear || !x->blend || col[3] != 0 || (fbbpp == 4 ? rd_u32(fp) != pix : rd_u16(fp) != (pix & 0xFFFFu)))) {
            *o = 0;
        }
        fp[0] = (uint8_t)pix;
        fp[1] = (uint8_t)(pix >> 8);
        if (fbbpp == 4) { fp[2] = (uint8_t)(pix >> 16); fp[3] = (uint8_t)(pix >> 24); }
    }
    x->npix++;
}

#if RW_SSE2
/* v / 255 rounded down in each 16-bit lane, as div255 */
PIXEL_FN __m128i div255_v(__m128i v) { return _mm_srli_epi16(_mm_mulhi_epu16(v, _mm_set1_epi16(-32639 /* 0x8081 */)), 7); }

/* Each lane of c * fa + d * fb (bytes in 16-bit lanes), over 255 rounded down, at most 255. The sum
   can pass 16 bits, so it is made in 32; past 255 * 255 the answer is 255, and below it
   (v + 1 + (v >> 8)) >> 8 is v / 255 exactly (checked for every value). */
PIXEL_FN __m128i mad255_v(__m128i c, __m128i fa, __m128i d, __m128i fb)
{
    const __m128i one = _mm_set1_epi32(1), top = _mm_set1_epi32(65025);
    __m128i lo = _mm_madd_epi16(_mm_unpacklo_epi16(c, d), _mm_unpacklo_epi16(fa, fb));
    __m128i over = _mm_cmpgt_epi32(lo, top);
    lo = _mm_or_si128(_mm_andnot_si128(over, lo), _mm_and_si128(over, top));
    lo = _mm_srli_epi32(_mm_add_epi32(_mm_add_epi32(lo, one), _mm_srli_epi32(lo, 8)), 8);
    return _mm_packs_epi32(lo, lo);
}

PIXEL_FN __m128i bytes_v(uint32_t c) { return _mm_unpacklo_epi8(_mm_cvtsi32_si128((int)c), _mm_setzero_si128()); }

/* fragment_k for the K_HOT states, the four channels at once (2027-01-02: the battle transitions draw
   over 0.8 million pixels a vblank, each about 30 ns on one thread before): the same integer
   arithmetic, so the same pixels. in and sp hold bytes in 16-bit lanes. Text blended over keeps
   fragment_k's way (own_gen, below): the caller's scalar colour is made only then. */
PIXEL_FN void fragment_hot(ctx *x, int px, int py, __m128i in, __m128i sp, float u, float v, float z, unsigned k)
{
    uint8_t *fp = x->fb + ((size_t)py * (size_t)x->fbw + (size_t)px) * 4;
    uint32_t dst, out, wa, sa, pix;
    __m128i c = (k & K_NOTEX) ? in : div255_v(_mm_mullo_epi16(in, bytes_v(sample_k(x, u, v, k)))), d, o16;
    int st;
    c = _mm_min_epi16(_mm_add_epi16(c, sp), _mm_set1_epi16(255));   /* (sp's alpha lane is 0) */
    sa = (uint32_t)_mm_extract_epi16(c, 3);
    if (((k & K_NOTEX) ? x->atest : !(k & K_NOATEST)) && !test(x->afunc, (int)sa & x->amask, x->aref & x->amask)) return;
    dst = rd_u32(fp);
    st = (int)(dst >> 24);
    wa = dst & 0xFF000000u;
    if ((k & K_NOTEX) && !x->ste) goto blend;
    if (!test(x->sfunc, x->sref & x->smask, st & x->smask)) { stencil_only(x, fp, dst, x->sop[0], st); return; }
    if ((k & K_Z) && x->zb) {
        uint8_t *zp = x->zb + ((size_t)py * (size_t)x->zbw + (size_t)px) * 2;
        uint16_t zv = depth(z);
        if (!test(x->zfunc, zv, (int)rd_u16(zp))) { stencil_only(x, fp, dst, x->sop[1], st); return; }
        if (x->zwrite) { zp[0] = (uint8_t)zv; zp[1] = (uint8_t)(zv >> 8); }
    }
    if (x->sop[2] != 0) wa = stencil_alpha(x, stencil_op(x, x->sop[2], st)) << 24;
blend:
    d = bytes_v(dst);
    if (k & K_NOBLEND)
        o16 = c;
    else if (k & K_BLEND_ALPHA)
        o16 = div255_v(_mm_add_epi16(_mm_mullo_epi16(c, _mm_set1_epi16((short)sa)), _mm_mullo_epi16(d, _mm_set1_epi16((short)(255 - sa)))));
    else
        o16 = mad255_v(c, (k & K_BLEND_AFIX) ? _mm_set1_epi16((short)sa) : bytes_v(x->bfa), d, bytes_v(x->bfb));
    out = (uint32_t)_mm_cvtsi128_si32(_mm_packus_epi16(o16, o16));
    pix = (out & 0xFFFFFFu) | wa;
    if (x->own && py < x->ownh && px < x->ownw) {   /* (see fragment_k's write) */
        uint8_t *o = x->own + (size_t)py * (size_t)x->ownw + (size_t)px;
        if (!(k & K_NOBLEND) && *o && *o == x->own_gen && x->own_px) {
            const int col[4] = {_mm_extract_epi16(c, 0), _mm_extract_epi16(c, 1), _mm_extract_epi16(c, 2), (int)sa};
            for (int sy = 0; sy < 2; sy++)
                for (int sx = 0; sx < 2; sx++) {
                    uint8_t *q = x->own_px + (((size_t)py * 2 + (size_t)sy) * (size_t)x->ownw * 2 + (size_t)px * 2 + (size_t)sx) * 4;
                    uint32_t o2 = blend_px(x, col, rd_u32(q), (k & K_BLEND_ALPHA) != 0, (k & K_BLEND_AFIX) != 0, !(k & (K_BLEND_ALPHA | K_BLEND_AFIX)), true);
                    o2 = (o2 & 0xFFFFFFu) | wa;
                    memcpy(q, &o2, 4);
                }
        } else if (*o && ((k & K_NOBLEND) || sa != 0 || dst != pix)) {
            *o = 0;
        }
    }
    memcpy(fp, &pix, 4);   /* (x86-64: little-endian) */
    x->npix++;
}
#endif

PIXEL_FN void fragment_i(ctx *x, int px, int py, const int *in, const int *sp, float u, float v, float z, int fg)
{
    fragment_k(x, px, py, in, sp, u, v, z, fg, 0);
}

/* A fog factor (0-1) as fragment_k takes it: 256 when the context has no fog. */
static int fog_i(const ctx *x, float f)
{
    int i = (int)(f * 256.0f + 0.5f);
    return !x->fog ? 256 : i < 0 ? 0 : i > 256 ? 256 : i;
}

/* One fragment: colour c (0-255 floats), texture coordinates, depth, fog factor (0-1). */
static void fragment(ctx *x, int px, int py, const float *c, const float *s, float u, float v, float z, float fog)
{
    int col[4], sp[3];
    for (int i = 0; i < 4; i++) col[i] = clamp255((int)(c[i] + 0.5f));
    if (!s) {
        fragment_i(x, px, py, col, NULL, u, v, z, fog_i(x, fog));
        return;
    }
    for (int i = 0; i < 3; i++) sp[i] = clamp255((int)(s[i] + 0.5f));
    fragment_i(x, px, py, col, sp, u, v, z, fog_i(x, fog));
}

/* ---- primitives in screen space ---- */

/* A sprite that only copies texels: nearest 8888 texels, not swizzled, modulated by or replacing the
   vertex colour, with no tests, blending, write masks or specular, into an 8888 target. The movies
   are drawn so (fifteen 32-pixel strips a frame, 1:1). The same arithmetic as fragment_i, without
   its per-pixel checks: about five times faster. */
static bool plain_copy(const ctx *x)
{
    return x->tex && !x->linear && x->tfmt == 3 && !x->tswz && (x->tfx == 0 || x->tfx == 3) && !x->dbl && !x->sep &&
           !x->atest && !x->ztest && !x->ste && !x->blend && !x->cmask && !x->amaskw && x->fbfmt == 3 && x->fbbpp == 4 &&
           !x->fog && !x->ctest && !x->lop;
}

/* A row of pixels ix0..ix1 drawn over a text layer, every one of them. */
static void own_clear(const ctx *x, int py, int ix0, int ix1)
{
    if (!x->own || py >= x->ownh || ix0 >= x->ownw || ix1 < ix0) return;
    if (ix1 >= x->ownw) ix1 = x->ownw - 1;
    memset(x->own + (size_t)py * (size_t)x->ownw + (size_t)ix0, 0, (size_t)(ix1 - ix0 + 1));
}

static void sprite_copy(ctx *x, const int *col, int ix0, int ix1, int iy0, int iy1, float x0, float y0, float u0,
                        float v0, float du, float dv)
{
    bool mod = x->tfx == 0;
    for (int py = band_next(x, iy0); py <= iy1; py = band_next(x, py + 1)) {
        float v = v0 + ((float)py + 0.5f - y0) * dv;
        const uint8_t *trow = x->tbase + (size_t)wrap(ifloor(v), x->th, x->clamp_v) * x->tstride;
        uint8_t *fp = x->fb + ((size_t)py * (size_t)x->fbw + (size_t)ix0) * 4;
        own_clear(x, py, ix0, ix1);
        for (int px = ix0; px <= ix1; px++, fp += 4) {
            int tx = wrap(ifloor(u0 + ((float)px + 0.5f - x0) * du), x->tw, x->clamp_u);
            uint32_t t = rd_u32(trow + (size_t)tx * 4), out;
            if (mod) {
                out = div255((uint32_t)col[0] * (t & 0xFF)) | div255((uint32_t)col[1] * (t >> 8 & 0xFF)) << 8 |
                      div255((uint32_t)col[2] * (t >> 16 & 0xFF)) << 16 |
                      (x->tcc ? div255((uint32_t)col[3] * (t >> 24)) : (uint32_t)col[3]) << 24;
            } else {
                out = (t & 0xFFFFFFu) | (x->tcc ? t >> 24 : (uint32_t)col[3]) << 24;
            }
            fp[0] = (uint8_t)out;
            fp[1] = (uint8_t)(out >> 8);
            fp[2] = (uint8_t)(out >> 16);
            fp[3] = (uint8_t)(out >> 24);
        }
        if (ix1 >= ix0) x->npix += (uint64_t)(ix1 - ix0 + 1);
    }
}

/* The same copy, nearest or bilinear, into an RGB565 target, which has no alpha to keep: every frame
   of the game ends with two (the drawn picture shrunk to 256 x 256 for the next effect, and copied
   to the displayed buffer, 196,000 pixels together; 2027-01-02). */
PIXEL_FN void copy_565_k(ctx *x, const int *col, int ix0, int ix1, int iy0, int iy1, float x0, float y0, float u0,
                         float v0, float du, float dv, unsigned k)
{
    const bool mod = x->tfx == 0 && (col[0] != 255 || col[1] != 255 || col[2] != 255);   /* (div255(255 t) is t) */
    for (int py = band_next(x, iy0); py <= iy1; py = band_next(x, py + 1)) {
        float v = v0 + ((float)py + 0.5f - y0) * dv;
        uint8_t *fp = x->fb + ((size_t)py * (size_t)x->fbw + (size_t)ix0) * 2;
        own_clear(x, py, ix0, ix1);
        for (int px = ix0; px <= ix1; px++, fp += 2) {
            uint32_t t = sample_k(x, u0 + ((float)px + 0.5f - x0) * du, v, k);
            if (mod)
                t = div255((uint32_t)col[0] * (t & 0xFF)) | div255((uint32_t)col[1] * (t >> 8 & 0xFF)) << 8 |
                    div255((uint32_t)col[2] * (t >> 16 & 0xFF)) << 16;
            t = (t >> 3 & 0x1Fu) | (t >> 5 & 0x7E0u) | (t >> 8 & 0xF800u);   /* (to_fmt) */
            fp[0] = (uint8_t)t;
            fp[1] = (uint8_t)(t >> 8);
        }
        if (ix1 >= ix0) x->npix += (uint64_t)(ix1 - ix0 + 1);
    }
}

static bool plain_copy_565(const ctx *x)
{
    return x->tex && x->tfmt == 3 && x->tbpp == 32 && !x->tswz && (x->tfx == 0 || x->tfx == 3) && !x->dbl && !x->sep && !x->atest &&
           !x->ztest && !x->ste && !x->blend && !x->cmask && !x->amaskw && x->fbfmt == 0 && x->fbbpp == 2 && !x->fog && !x->ctest && !x->lop;
}

static void sprite_copy_565(ctx *x, const int *col, int ix0, int ix1, int iy0, int iy1, float x0, float y0, float u0,
                            float v0, float du, float dv)
{
    if (x->linear) copy_565_k(x, col, ix0, ix1, iy0, iy1, x0, y0, u0, v0, du, dv, K_HOT | K_PLAIN | K_T8888 | K_LIN);
    else copy_565_k(x, col, ix0, ix1, iy0, iy1, x0, y0, u0, v0, du, dv, K_HOT | K_PLAIN | K_T8888);
}

static bool hot_state(const ctx *x);
static int hot_index(const ctx *x);

/* A sprite's pixels in one of the fast loops (K_HOT, as for triangles): the same arithmetic as the
   general loop below, pixel for pixel. Sprites carry the menus, text and many 2D layers all through
   the game (2026-12-09). */
PIXEL_FN void sprite_k(ctx *x, const int *col, const int *sp, int ix0, int ix1, int iy0, int iy1, float x0, float y0,
                       float u0, float v0, float du, float dv, float z, unsigned k)
{
    for (int py = band_next(x, iy0); py <= iy1; py = band_next(x, py + 1)) {
        float v = v0 + ((float)py + 0.5f - y0) * dv;
#if RW_SSE2
        if (k & K_HOT) {
            const __m128i cv = _mm_packs_epi32(_mm_loadu_si128((const __m128i *)col), _mm_setzero_si128());
            const __m128i sv = _mm_packs_epi32(_mm_setr_epi32(sp[0], sp[1], sp[2], 0), _mm_setzero_si128());
            for (int px = ix0; px <= ix1; px++) fragment_hot(x, px, py, cv, sv, u0 + ((float)px + 0.5f - x0) * du, v, z, k);
            continue;
        }
#endif
        for (int px = ix0; px <= ix1; px++)
            fragment_k(x, px, py, col, sp, u0 + ((float)px + 0.5f - x0) * du, v, z, 256, k);
    }
}

typedef void (*sprite_fn)(ctx *, const int *, const int *, int, int, int, int, float, float, float, float, float, float, float);
#define HOT_SPR(n, kk)     static void spr_hot_##n(ctx *x, const int *col, const int *sp, int ix0, int ix1, int iy0, int iy1, float x0, float y0,                             float u0, float v0, float du, float dv, float z)     { sprite_k(x, col, sp, ix0, ix1, iy0, iy1, x0, y0, u0, v0, du, dv, z, kk); }
HOT_SPR(0, K_HOT)
HOT_SPR(1, K_HOT | K_PAL8)
HOT_SPR(2, K_HOT | K_PLAIN)
HOT_SPR(3, K_HOT | K_PAL8 | K_PLAIN)
HOT_SPR(4, K_HOT | K_BLEND_ALPHA)
HOT_SPR(5, K_HOT | K_PAL8 | K_BLEND_ALPHA)
HOT_SPR(6, K_HOT | K_PLAIN | K_BLEND_ALPHA)
HOT_SPR(7, K_HOT | K_PAL8 | K_PLAIN | K_BLEND_ALPHA)
HOT_SPR(8, K_HOT | K_BLEND_AFIX)
HOT_SPR(9, K_HOT | K_PAL8 | K_BLEND_AFIX)
HOT_SPR(10, K_HOT | K_PLAIN | K_BLEND_AFIX)
HOT_SPR(11, K_HOT | K_PAL8 | K_PLAIN | K_BLEND_AFIX)
HOT_SPR(16, K_HOT | K_LIN)
HOT_SPR(17, K_HOT | K_PAL8 | K_LIN)
HOT_SPR(18, K_HOT | K_PLAIN | K_LIN)
HOT_SPR(19, K_HOT | K_PAL8 | K_PLAIN | K_LIN)
HOT_SPR(20, K_HOT | K_BLEND_ALPHA | K_LIN)
HOT_SPR(21, K_HOT | K_PAL8 | K_BLEND_ALPHA | K_LIN)
HOT_SPR(22, K_HOT | K_PLAIN | K_BLEND_ALPHA | K_LIN)
HOT_SPR(23, K_HOT | K_PAL8 | K_PLAIN | K_BLEND_ALPHA | K_LIN)
HOT_SPR(24, K_HOT | K_BLEND_AFIX | K_LIN)
HOT_SPR(25, K_HOT | K_PAL8 | K_BLEND_AFIX | K_LIN)
HOT_SPR(26, K_HOT | K_PLAIN | K_BLEND_AFIX | K_LIN)
HOT_SPR(27, K_HOT | K_PAL8 | K_PLAIN | K_BLEND_AFIX | K_LIN)
HOT_SPR(32, K_HOT | K_Z)
HOT_SPR(33, K_HOT | K_PAL8 | K_Z)
HOT_SPR(34, K_HOT | K_PLAIN | K_Z)
HOT_SPR(35, K_HOT | K_PAL8 | K_PLAIN | K_Z)
HOT_SPR(36, K_HOT | K_BLEND_ALPHA | K_Z)
HOT_SPR(37, K_HOT | K_PAL8 | K_BLEND_ALPHA | K_Z)
HOT_SPR(38, K_HOT | K_PLAIN | K_BLEND_ALPHA | K_Z)
HOT_SPR(39, K_HOT | K_PAL8 | K_PLAIN | K_BLEND_ALPHA | K_Z)
HOT_SPR(40, K_HOT | K_BLEND_AFIX | K_Z)
HOT_SPR(41, K_HOT | K_PAL8 | K_BLEND_AFIX | K_Z)
HOT_SPR(42, K_HOT | K_PLAIN | K_BLEND_AFIX | K_Z)
HOT_SPR(43, K_HOT | K_PAL8 | K_PLAIN | K_BLEND_AFIX | K_Z)
HOT_SPR(48, K_HOT | K_LIN | K_Z)
HOT_SPR(49, K_HOT | K_PAL8 | K_LIN | K_Z)
HOT_SPR(50, K_HOT | K_PLAIN | K_LIN | K_Z)
HOT_SPR(51, K_HOT | K_PAL8 | K_PLAIN | K_LIN | K_Z)
HOT_SPR(52, K_HOT | K_BLEND_ALPHA | K_LIN | K_Z)
HOT_SPR(53, K_HOT | K_PAL8 | K_BLEND_ALPHA | K_LIN | K_Z)
HOT_SPR(54, K_HOT | K_PLAIN | K_BLEND_ALPHA | K_LIN | K_Z)
HOT_SPR(55, K_HOT | K_PAL8 | K_PLAIN | K_BLEND_ALPHA | K_LIN | K_Z)
HOT_SPR(56, K_HOT | K_BLEND_AFIX | K_LIN | K_Z)
HOT_SPR(57, K_HOT | K_PAL8 | K_BLEND_AFIX | K_LIN | K_Z)
HOT_SPR(58, K_HOT | K_PLAIN | K_BLEND_AFIX | K_LIN | K_Z)
HOT_SPR(59, K_HOT | K_PAL8 | K_PLAIN | K_BLEND_AFIX | K_LIN | K_Z)
HOT_SPR(64, K_HOT | K_NOATEST)
HOT_SPR(65, K_HOT | K_PAL8 | K_NOATEST)
HOT_SPR(66, K_HOT | K_PLAIN | K_NOATEST)
HOT_SPR(67, K_HOT | K_PAL8 | K_PLAIN | K_NOATEST)
HOT_SPR(68, K_HOT | K_BLEND_ALPHA | K_NOATEST)
HOT_SPR(69, K_HOT | K_PAL8 | K_BLEND_ALPHA | K_NOATEST)
HOT_SPR(70, K_HOT | K_PLAIN | K_BLEND_ALPHA | K_NOATEST)
HOT_SPR(71, K_HOT | K_PAL8 | K_PLAIN | K_BLEND_ALPHA | K_NOATEST)
HOT_SPR(72, K_HOT | K_BLEND_AFIX | K_NOATEST)
HOT_SPR(73, K_HOT | K_PAL8 | K_BLEND_AFIX | K_NOATEST)
HOT_SPR(74, K_HOT | K_PLAIN | K_BLEND_AFIX | K_NOATEST)
HOT_SPR(75, K_HOT | K_PAL8 | K_PLAIN | K_BLEND_AFIX | K_NOATEST)
HOT_SPR(80, K_HOT | K_LIN | K_NOATEST)
HOT_SPR(81, K_HOT | K_PAL8 | K_LIN | K_NOATEST)
HOT_SPR(82, K_HOT | K_PLAIN | K_LIN | K_NOATEST)
HOT_SPR(83, K_HOT | K_PAL8 | K_PLAIN | K_LIN | K_NOATEST)
HOT_SPR(84, K_HOT | K_BLEND_ALPHA | K_LIN | K_NOATEST)
HOT_SPR(85, K_HOT | K_PAL8 | K_BLEND_ALPHA | K_LIN | K_NOATEST)
HOT_SPR(86, K_HOT | K_PLAIN | K_BLEND_ALPHA | K_LIN | K_NOATEST)
HOT_SPR(87, K_HOT | K_PAL8 | K_PLAIN | K_BLEND_ALPHA | K_LIN | K_NOATEST)
HOT_SPR(88, K_HOT | K_BLEND_AFIX | K_LIN | K_NOATEST)
HOT_SPR(89, K_HOT | K_PAL8 | K_BLEND_AFIX | K_LIN | K_NOATEST)
HOT_SPR(90, K_HOT | K_PLAIN | K_BLEND_AFIX | K_LIN | K_NOATEST)
HOT_SPR(91, K_HOT | K_PAL8 | K_PLAIN | K_BLEND_AFIX | K_LIN | K_NOATEST)
HOT_SPR(96, K_HOT | K_Z | K_NOATEST)
HOT_SPR(97, K_HOT | K_PAL8 | K_Z | K_NOATEST)
HOT_SPR(98, K_HOT | K_PLAIN | K_Z | K_NOATEST)
HOT_SPR(99, K_HOT | K_PAL8 | K_PLAIN | K_Z | K_NOATEST)
HOT_SPR(100, K_HOT | K_BLEND_ALPHA | K_Z | K_NOATEST)
HOT_SPR(101, K_HOT | K_PAL8 | K_BLEND_ALPHA | K_Z | K_NOATEST)
HOT_SPR(102, K_HOT | K_PLAIN | K_BLEND_ALPHA | K_Z | K_NOATEST)
HOT_SPR(103, K_HOT | K_PAL8 | K_PLAIN | K_BLEND_ALPHA | K_Z | K_NOATEST)
HOT_SPR(104, K_HOT | K_BLEND_AFIX | K_Z | K_NOATEST)
HOT_SPR(105, K_HOT | K_PAL8 | K_BLEND_AFIX | K_Z | K_NOATEST)
HOT_SPR(106, K_HOT | K_PLAIN | K_BLEND_AFIX | K_Z | K_NOATEST)
HOT_SPR(107, K_HOT | K_PAL8 | K_PLAIN | K_BLEND_AFIX | K_Z | K_NOATEST)
HOT_SPR(112, K_HOT | K_LIN | K_Z | K_NOATEST)
HOT_SPR(113, K_HOT | K_PAL8 | K_LIN | K_Z | K_NOATEST)
HOT_SPR(114, K_HOT | K_PLAIN | K_LIN | K_Z | K_NOATEST)
HOT_SPR(115, K_HOT | K_PAL8 | K_PLAIN | K_LIN | K_Z | K_NOATEST)
HOT_SPR(116, K_HOT | K_BLEND_ALPHA | K_LIN | K_Z | K_NOATEST)
HOT_SPR(117, K_HOT | K_PAL8 | K_BLEND_ALPHA | K_LIN | K_Z | K_NOATEST)
HOT_SPR(118, K_HOT | K_PLAIN | K_BLEND_ALPHA | K_LIN | K_Z | K_NOATEST)
HOT_SPR(119, K_HOT | K_PAL8 | K_PLAIN | K_BLEND_ALPHA | K_LIN | K_Z | K_NOATEST)
HOT_SPR(120, K_HOT | K_BLEND_AFIX | K_LIN | K_Z | K_NOATEST)
HOT_SPR(121, K_HOT | K_PAL8 | K_BLEND_AFIX | K_LIN | K_Z | K_NOATEST)
HOT_SPR(122, K_HOT | K_PLAIN | K_BLEND_AFIX | K_LIN | K_Z | K_NOATEST)
HOT_SPR(123, K_HOT | K_PAL8 | K_PLAIN | K_BLEND_AFIX | K_LIN | K_Z | K_NOATEST)
HOT_SPR(128, K_HOT | K_T565)
HOT_SPR(130, K_HOT | K_PLAIN | K_T565)
HOT_SPR(132, K_HOT | K_BLEND_ALPHA | K_T565)
HOT_SPR(134, K_HOT | K_PLAIN | K_BLEND_ALPHA | K_T565)
HOT_SPR(136, K_HOT | K_BLEND_AFIX | K_T565)
HOT_SPR(138, K_HOT | K_PLAIN | K_BLEND_AFIX | K_T565)
HOT_SPR(144, K_HOT | K_LIN | K_T565)
HOT_SPR(146, K_HOT | K_PLAIN | K_LIN | K_T565)
HOT_SPR(148, K_HOT | K_BLEND_ALPHA | K_LIN | K_T565)
HOT_SPR(150, K_HOT | K_PLAIN | K_BLEND_ALPHA | K_LIN | K_T565)
HOT_SPR(152, K_HOT | K_BLEND_AFIX | K_LIN | K_T565)
HOT_SPR(154, K_HOT | K_PLAIN | K_BLEND_AFIX | K_LIN | K_T565)
HOT_SPR(160, K_HOT | K_Z | K_T565)
HOT_SPR(162, K_HOT | K_PLAIN | K_Z | K_T565)
HOT_SPR(164, K_HOT | K_BLEND_ALPHA | K_Z | K_T565)
HOT_SPR(166, K_HOT | K_PLAIN | K_BLEND_ALPHA | K_Z | K_T565)
HOT_SPR(168, K_HOT | K_BLEND_AFIX | K_Z | K_T565)
HOT_SPR(170, K_HOT | K_PLAIN | K_BLEND_AFIX | K_Z | K_T565)
HOT_SPR(176, K_HOT | K_LIN | K_Z | K_T565)
HOT_SPR(178, K_HOT | K_PLAIN | K_LIN | K_Z | K_T565)
HOT_SPR(180, K_HOT | K_BLEND_ALPHA | K_LIN | K_Z | K_T565)
HOT_SPR(182, K_HOT | K_PLAIN | K_BLEND_ALPHA | K_LIN | K_Z | K_T565)
HOT_SPR(184, K_HOT | K_BLEND_AFIX | K_LIN | K_Z | K_T565)
HOT_SPR(186, K_HOT | K_PLAIN | K_BLEND_AFIX | K_LIN | K_Z | K_T565)
HOT_SPR(192, K_HOT | K_NOATEST | K_T565)
HOT_SPR(194, K_HOT | K_PLAIN | K_NOATEST | K_T565)
HOT_SPR(196, K_HOT | K_BLEND_ALPHA | K_NOATEST | K_T565)
HOT_SPR(198, K_HOT | K_PLAIN | K_BLEND_ALPHA | K_NOATEST | K_T565)
HOT_SPR(200, K_HOT | K_BLEND_AFIX | K_NOATEST | K_T565)
HOT_SPR(202, K_HOT | K_PLAIN | K_BLEND_AFIX | K_NOATEST | K_T565)
HOT_SPR(208, K_HOT | K_LIN | K_NOATEST | K_T565)
HOT_SPR(210, K_HOT | K_PLAIN | K_LIN | K_NOATEST | K_T565)
HOT_SPR(212, K_HOT | K_BLEND_ALPHA | K_LIN | K_NOATEST | K_T565)
HOT_SPR(214, K_HOT | K_PLAIN | K_BLEND_ALPHA | K_LIN | K_NOATEST | K_T565)
HOT_SPR(216, K_HOT | K_BLEND_AFIX | K_LIN | K_NOATEST | K_T565)
HOT_SPR(218, K_HOT | K_PLAIN | K_BLEND_AFIX | K_LIN | K_NOATEST | K_T565)
HOT_SPR(224, K_HOT | K_Z | K_NOATEST | K_T565)
HOT_SPR(226, K_HOT | K_PLAIN | K_Z | K_NOATEST | K_T565)
HOT_SPR(228, K_HOT | K_BLEND_ALPHA | K_Z | K_NOATEST | K_T565)
HOT_SPR(230, K_HOT | K_PLAIN | K_BLEND_ALPHA | K_Z | K_NOATEST | K_T565)
HOT_SPR(232, K_HOT | K_BLEND_AFIX | K_Z | K_NOATEST | K_T565)
HOT_SPR(234, K_HOT | K_PLAIN | K_BLEND_AFIX | K_Z | K_NOATEST | K_T565)
HOT_SPR(240, K_HOT | K_LIN | K_Z | K_NOATEST | K_T565)
HOT_SPR(242, K_HOT | K_PLAIN | K_LIN | K_Z | K_NOATEST | K_T565)
HOT_SPR(244, K_HOT | K_BLEND_ALPHA | K_LIN | K_Z | K_NOATEST | K_T565)
HOT_SPR(246, K_HOT | K_PLAIN | K_BLEND_ALPHA | K_LIN | K_Z | K_NOATEST | K_T565)
HOT_SPR(248, K_HOT | K_BLEND_AFIX | K_LIN | K_Z | K_NOATEST | K_T565)
HOT_SPR(250, K_HOT | K_PLAIN | K_BLEND_AFIX | K_LIN | K_Z | K_NOATEST | K_T565)

static const sprite_fn spr_hot[256] = {
        spr_hot_0, spr_hot_1, spr_hot_2, spr_hot_3,
        spr_hot_4, spr_hot_5, spr_hot_6, spr_hot_7,
        spr_hot_8, spr_hot_9, spr_hot_10, spr_hot_11,
        NULL, NULL, NULL, NULL,
        spr_hot_16, spr_hot_17, spr_hot_18, spr_hot_19,
        spr_hot_20, spr_hot_21, spr_hot_22, spr_hot_23,
        spr_hot_24, spr_hot_25, spr_hot_26, spr_hot_27,
        NULL, NULL, NULL, NULL,
        spr_hot_32, spr_hot_33, spr_hot_34, spr_hot_35,
        spr_hot_36, spr_hot_37, spr_hot_38, spr_hot_39,
        spr_hot_40, spr_hot_41, spr_hot_42, spr_hot_43,
        NULL, NULL, NULL, NULL,
        spr_hot_48, spr_hot_49, spr_hot_50, spr_hot_51,
        spr_hot_52, spr_hot_53, spr_hot_54, spr_hot_55,
        spr_hot_56, spr_hot_57, spr_hot_58, spr_hot_59,
        NULL, NULL, NULL, NULL,
        spr_hot_64, spr_hot_65, spr_hot_66, spr_hot_67,
        spr_hot_68, spr_hot_69, spr_hot_70, spr_hot_71,
        spr_hot_72, spr_hot_73, spr_hot_74, spr_hot_75,
        NULL, NULL, NULL, NULL,
        spr_hot_80, spr_hot_81, spr_hot_82, spr_hot_83,
        spr_hot_84, spr_hot_85, spr_hot_86, spr_hot_87,
        spr_hot_88, spr_hot_89, spr_hot_90, spr_hot_91,
        NULL, NULL, NULL, NULL,
        spr_hot_96, spr_hot_97, spr_hot_98, spr_hot_99,
        spr_hot_100, spr_hot_101, spr_hot_102, spr_hot_103,
        spr_hot_104, spr_hot_105, spr_hot_106, spr_hot_107,
        NULL, NULL, NULL, NULL,
        spr_hot_112, spr_hot_113, spr_hot_114, spr_hot_115,
        spr_hot_116, spr_hot_117, spr_hot_118, spr_hot_119,
        spr_hot_120, spr_hot_121, spr_hot_122, spr_hot_123,
        NULL, NULL, NULL, NULL,
        spr_hot_128, NULL, spr_hot_130, NULL,
        spr_hot_132, NULL, spr_hot_134, NULL,
        spr_hot_136, NULL, spr_hot_138, NULL,
        NULL, NULL, NULL, NULL,
        spr_hot_144, NULL, spr_hot_146, NULL,
        spr_hot_148, NULL, spr_hot_150, NULL,
        spr_hot_152, NULL, spr_hot_154, NULL,
        NULL, NULL, NULL, NULL,
        spr_hot_160, NULL, spr_hot_162, NULL,
        spr_hot_164, NULL, spr_hot_166, NULL,
        spr_hot_168, NULL, spr_hot_170, NULL,
        NULL, NULL, NULL, NULL,
        spr_hot_176, NULL, spr_hot_178, NULL,
        spr_hot_180, NULL, spr_hot_182, NULL,
        spr_hot_184, NULL, spr_hot_186, NULL,
        NULL, NULL, NULL, NULL,
        spr_hot_192, NULL, spr_hot_194, NULL,
        spr_hot_196, NULL, spr_hot_198, NULL,
        spr_hot_200, NULL, spr_hot_202, NULL,
        NULL, NULL, NULL, NULL,
        spr_hot_208, NULL, spr_hot_210, NULL,
        spr_hot_212, NULL, spr_hot_214, NULL,
        spr_hot_216, NULL, spr_hot_218, NULL,
        NULL, NULL, NULL, NULL,
        spr_hot_224, NULL, spr_hot_226, NULL,
        spr_hot_228, NULL, spr_hot_230, NULL,
        spr_hot_232, NULL, spr_hot_234, NULL,
        NULL, NULL, NULL, NULL,
        spr_hot_240, NULL, spr_hot_242, NULL,
        spr_hot_244, NULL, spr_hot_246, NULL,
        spr_hot_248, NULL, spr_hot_250, NULL,
        NULL, NULL, NULL, NULL,
};

static void draw_sprite(ctx *x, const vtx *a, const vtx *b)
{
    float x0 = a->x, x1 = b->x, y0 = a->y, y1 = b->y, u0 = a->u, u1 = b->u, v0 = a->v, v1 = b->v;
    int ix0, ix1, iy0, iy1;
    if (x1 < x0) { float t = x0; x0 = x1; x1 = t; t = u0; u0 = u1; u1 = t; }
    if (y1 < y0) { float t = y0; y0 = y1; y1 = t; t = v0; v0 = v1; v1 = t; }
    ix0 = (int)ceilf(x0 - 0.5f); ix1 = (int)ceilf(x1 - 0.5f) - 1;
    iy0 = (int)ceilf(y0 - 0.5f); iy1 = (int)ceilf(y1 - 0.5f) - 1;
    if (ix0 < x->sx0) ix0 = x->sx0;
    if (iy0 < x->sy0) iy0 = x->sy0;
    if (ix1 > x->sx1) ix1 = x->sx1;
    if (iy1 > x->sy1) iy1 = x->sy1;
    if (x->clear) {   /* clear mode: one colour and depth for the whole rectangle (fragment's clear, in rows) */
        const float *c = b->c;
        float z = b->z;
        uint32_t src = 0, keep = 0, pix;
        uint16_t zv = (uint16_t)(z < 0.0f ? 0 : z > 65535.0f ? 65535 : (int)z);
        for (int i = 0; i < 4; i++) src |= (uint32_t)clamp255((int)(c[i] + 0.5f)) << (8 * i);
        if (!(x->clear_flags & 1)) keep |= 0xFFFFFFu;
        if (!(x->clear_flags & 2)) keep |= 0xFF000000u;
        src &= ~keep;
        pix = to_fmt(src, x->fbfmt);
        for (int py = band_next(x, iy0); py <= iy1; py = band_next(x, py + 1)) {
            uint8_t *fp = x->fb + ((size_t)py * (size_t)x->fbw + (size_t)ix0) * (size_t)x->fbbpp;
            uint8_t *zp = (x->clear_flags & 4) && x->zb ? x->zb + ((size_t)py * (size_t)x->zbw + (size_t)ix0) * 2 : NULL;
            if (x->clear_flags & 1) own_clear(x, py, ix0, ix1);
            for (int px = ix0; px <= ix1; px++, fp += x->fbbpp) {
                uint32_t p = pix;
                if (keep) p = to_fmt((from_fmt(x->fbbpp == 4 ? rd_u32(fp) : rd_u16(fp), x->fbfmt) & keep) | src, x->fbfmt);
                fp[0] = (uint8_t)p;
                fp[1] = (uint8_t)(p >> 8);
                if (x->fbbpp == 4) { fp[2] = (uint8_t)(p >> 16); fp[3] = (uint8_t)(p >> 24); }
                if (zp) { zp[0] = (uint8_t)zv; zp[1] = (uint8_t)(zv >> 8); zp += 2; }
            }
            if (ix1 >= ix0) x->npix += (uint64_t)(ix1 - ix0 + 1);
        }
        return;
    }
    {
        float du = x1 > x0 ? (u1 - u0) / (x1 - x0) : 0, dv = y1 > y0 ? (v1 - v0) / (y1 - y0) : 0;
        int col[4], sp[3];
        for (int i = 0; i < 4; i++) col[i] = clamp255((int)(b->c[i] + 0.5f));
        for (int i = 0; i < 3; i++) sp[i] = clamp255((int)(b->s[i] + 0.5f));
        if (plain_copy(x)) {
            sprite_copy(x, col, ix0, ix1, iy0, iy1, x0, y0, u0, v0, du, dv);
            return;
        }
        if (plain_copy_565(x)) {
            sprite_copy_565(x, col, ix0, ix1, iy0, iy1, x0, y0, u0, v0, du, dv);
            return;
        }
        if (hot_state(x)) {
            /* the fast loops always add the separate specular: zero here without LIGHT_MODE 1 */
            static const int none[3] = {0, 0, 0};
            spr_hot[hot_index(x)](x, col, x->sep ? sp : none, ix0, ix1, iy0, iy1, x0, y0, u0, v0, du, dv, b->z);
            return;
        }
        int fg = fog_i(x, b->fog);
        for (int py = band_next(x, iy0); py <= iy1; py = band_next(x, py + 1)) {
            float v = v0 + ((float)py + 0.5f - y0) * dv;
            for (int px = ix0; px <= ix1; px++)
                fragment_i(x, px, py, col, x->sep ? sp : NULL, u0 + ((float)px + 0.5f - x0) * du, v, b->z, fg);
        }
    }
}

static float edge(float ax, float ay, float bx, float by, float px, float py)
{
    return (bx - ax) * (py - ay) - (by - ay) * (px - ax);
}

static bool top_left(const vtx *a, const vtx *b, bool cw)
{
    float dx = b->x - a->x, dy = b->y - a->y;
    if (!cw) { dx = -dx; dy = -dy; }
    return (dy == 0 && dx > 0) || dy < 0;
}

/* One pixel of a triangle, inside it, from its weights: its colour (or the triangle's one colour)
   and specular, then the fragment. */
PIXEL_FN void tri_pixel(ctx *x, int px, int py, float w0, float w1, float w2, float iq, float u, float vv, float z, int fg,
                        bool same, const int *flat_i, const int *flat_si, bool sep, float (*cw_)[4],
                        float (*sw_)[3], unsigned k)
{
    float c[4], sc[3];
    int ci[4], si[3];
#if RW_SSE2
    if (k & K_HOT) {
        __m128i cv, sv = _mm_setzero_si128();
        if (same) {
            cv = _mm_packs_epi32(_mm_loadu_si128((const __m128i *)flat_i), sv);
            if (sep) sv = _mm_packs_epi32(_mm_setr_epi32(flat_si[0], flat_si[1], flat_si[2], 0), sv);
        } else {
            /* as the loops below, four lanes: weights, 1 / w, rounding, the clamp to 0-255 */
            const __m128 v0 = _mm_set1_ps(w0), v1 = _mm_set1_ps(w1), v2 = _mm_set1_ps(w2), vq = _mm_set1_ps(iq), half = _mm_set1_ps(0.5f);
            __m128 f = _mm_mul_ps(_mm_add_ps(_mm_add_ps(_mm_mul_ps(v0, _mm_loadu_ps(cw_[0])), _mm_mul_ps(v1, _mm_loadu_ps(cw_[1]))),
                                             _mm_mul_ps(v2, _mm_loadu_ps(cw_[2]))), vq);
            cv = _mm_packs_epi32(_mm_cvttps_epi32(_mm_add_ps(f, half)), sv);
            cv = _mm_unpacklo_epi8(_mm_packus_epi16(cv, cv), sv);
            if (sep && x->sep) {
                for (int i = 0; i < 3; i++) sc[i] = (w0 * sw_[0][i] + w1 * sw_[1][i] + w2 * sw_[2][i]) * iq;
                for (int i = 0; i < 3; i++) si[i] = clamp255((int)(sc[i] + 0.5f));
                sv = _mm_packs_epi32(_mm_setr_epi32(si[0], si[1], si[2], 0), sv);
            }
        }
        fragment_hot(x, px, py, cv, sv, u, vv, z, k);
        return;
    }
#endif
    if (same) {
        fragment_k(x, px, py, flat_i, sep ? flat_si : NULL, u, vv, z, fg, k);
        return;
    }
    for (int i = 0; i < 4; i++) c[i] = (w0 * cw_[0][i] + w1 * cw_[1][i] + w2 * cw_[2][i]) * iq;
    for (int i = 0; i < 4; i++) ci[i] = clamp255((int)(c[i] + 0.5f));   /* as fragment() */
    if (sep) {
        for (int i = 0; i < 3; i++) sc[i] = (w0 * sw_[0][i] + w1 * sw_[1][i] + w2 * sw_[2][i]) * iq;
        for (int i = 0; i < 3; i++) si[i] = clamp255((int)(sc[i] + 0.5f));
    }
    fragment_k(x, px, py, ci, sep ? si : NULL, u, vv, z, fg, k);
}

/* floorf and ceilf to int without the library calls (MSVC calls them, and the battle effects set up
   150,000 triangles a vblank, 2026-12-09); the same for every float in int's range. */
static inline int floor_i(float f)
{
    int i;
    if (!(f > -2.0e9f && f < 2.0e9f)) return (int)floorf(f);
    i = (int)f;
    return (float)i > f ? i - 1 : i;
}

static inline int ceil_i(float f)
{
    int i;
    if (!(f > -2.0e9f && f < 2.0e9f)) return (int)ceilf(f);
    i = (int)f;
    return (float)i < f ? i + 1 : i;
}

static inline float min3f(float a, float b, float c) { float m = a < b ? a : b; return c < m ? c : m; }
static inline float max3f(float a, float b, float c) { float m = a > b ? a : b; return c > m ? c : m; }

PIXEL_FN void triangle_k(ctx *x, const vtx *v0, const vtx *v1, const vtx *v2, unsigned k)
{
    const bool sep = (k & K_HOT) || x->sep;
    float area = edge(v0->x, v0->y, v1->x, v1->y, v2->x, v2->y);
    float minx, maxx, miny, maxy;
    bool cw;
    int ix0, ix1, iy0, iy1;
    float iw[3], uw[3], vw[3], fw[3];
    const vtx *v[3] = {v0, v1, v2};
    const bool fog = !(k & K_HOT) && x->fog;
    if (area == 0.0f || area != area) return;   /* (a NaN coordinate makes the area NaN) */
    cw = area > 0;
    minx = min3f(v0->x, v1->x, v2->x); maxx = max3f(v0->x, v1->x, v2->x);
    miny = min3f(v0->y, v1->y, v2->y); maxy = max3f(v0->y, v1->y, v2->y);
    /* the pixels whose centres the box holds, a 64th of a pixel wider for the edges' rounding: the
       battle swirl's 36,000 triangles cover three pixels each, where a wider box costs the most */
    ix0 = ceil_i(minx - 0.515625f); ix1 = floor_i(maxx - 0.484375f);
    iy0 = ceil_i(miny - 0.515625f); iy1 = floor_i(maxy - 0.484375f);
    if (ix0 < x->sx0) ix0 = x->sx0;
    if (iy0 < x->sy0) iy0 = x->sy0;
    if (ix1 > x->sx1) ix1 = x->sx1;
    if (iy1 > x->sy1) iy1 = x->sy1;
    iy0 = band_next(x, iy0);
    if (ix0 > ix1 || iy0 > iy1) return;
    for (int i = 0; i < 3; i++) {   /* perspective: interpolate attribute / w and 1 / w */
        float w = v[i]->w > 1e-6f || v[i]->w < -1e-6f ? v[i]->w : 1e-6f;
        iw[i] = 1.0f / w;
        uw[i] = v[i]->u * iw[i];
        vw[i] = v[i]->v * iw[i];
        fw[i] = v[i]->fog * iw[i];
    }
    {
        bool tl0 = top_left(v1, v2, cw), tl1 = top_left(v2, v0, cw), tl2 = top_left(v0, v1, cw);
        float inv_area = 1.0f / area, cw_[3][4], sw_[3][3];   /* colour and specular / w at each corner */
        /* one colour at every corner: the interpolation gives it back to well under half a step, so
           the fragment's rounding sees the same value */
        bool same = x->flat || (memcmp(v0->c, v1->c, sizeof v0->c) == 0 && memcmp(v0->c, v2->c, sizeof v0->c) == 0);
        bool same_s = x->flat || (memcmp(v0->s, v1->s, sizeof v0->s) == 0 && memcmp(v0->s, v2->s, sizeof v0->s) == 0);
        const float *flat_c = x->flat ? v2->c : v0->c, *flat_s = x->flat ? v2->s : v0->s;
        int flat_i[4], flat_si[3];
        for (int i = 0; i < 4; i++) flat_i[i] = clamp255((int)(flat_c[i] + 0.5f));
        for (int i = 0; i < 3; i++) flat_si[i] = clamp255((int)(flat_s[i] + 0.5f));
        if (sep && !same_s) same = false;
        for (int n = 0; n < 3 && !same; n++) {
            for (int i = 0; i < 4; i++) cw_[n][i] = v[n]->c[i] * iw[n];
            for (int i = 0; i < 3; i++) sw_[n][i] = v[n]->s[i] * iw[n];
        }
        /* Inside or not is asked of all three edges themselves (w0, w1, s2). The weight w2 is 1 - w0 - w1,
           whose rounding can put a pixel centre that lies exactly on the third edge a hair outside both
           triangles sharing it: a row of black dashes across the world map whenever its tiles met at
           y + 0.5 while Cecil walked. */
        for (int py = band_next(x, iy0); py <= iy1; py = band_next(x, py + 1)) {
            float cy = (float)py + 0.5f;
            /* The row's span from the three edges, two pixels wide of the true boundary so float
               rounding can't lose a pixel; the exact test below still decides each one. Inside
               means edge * sign(area) >= 0, and each edge is K - D (cx - ax) along the row. */
            float xl = (float)ix0, xr = (float)ix1;
            int sx0, sx1;
            for (int e = 0; e < 3 && ix1 - ix0 > 7; e++) {   /* (a narrow box: testing its pixels costs less than three divisions) */
                const vtx *ea = v[(e + 1) % 3], *eb = v[(e + 2) % 3];
                float d = eb->y - ea->y, kd = (eb->x - ea->x) * (cy - ea->y);
                float sd = cw ? d : -d, bx;
                if (sd == 0.0f) continue;
                bx = ea->x + kd / d - 0.5f;   /* the boundary as a pixel index */
                if (sd > 0) { if (bx < xr) xr = bx; }
                else if (bx > xl) xl = bx;
            }
            if (!(xl <= xr + 4.0f)) continue;   /* (NaN too) */
            sx0 = xl - 2.0f > (float)ix0 ? (int)(xl - 2.0f) : ix0;
            sx1 = xr + 2.0f < (float)ix1 ? (int)(xr + 2.0f) + 1 : ix1;
            int px = sx0;
#if RW_SSE2
            /* Four pixels at a time: each lane does the scalar loop's operations below in its order
               (the same to the bit; IEEE products and quotients don't depend on the lane), and the
               pixels inside then go through tri_pixel one by one, left to right, as before. */
            if (!fog) {
                const __m128 vhalf = _mm_set1_ps(0.5f), vone = _mm_set1_ps(1.0f), vinv = _mm_set1_ps(inv_area);
                /* edge(a, b, cx, cy) = (bx - ax) * (cy - ay) - (by - ay) * (cx - ax) */
                const __m128 e0k = _mm_set1_ps((v2->x - v1->x) * (cy - v1->y)), e0d = _mm_set1_ps(v2->y - v1->y), e0x = _mm_set1_ps(v1->x);
                const __m128 e1k = _mm_set1_ps((v0->x - v2->x) * (cy - v2->y)), e1d = _mm_set1_ps(v0->y - v2->y), e1x = _mm_set1_ps(v2->x);
                const __m128 e2k = _mm_set1_ps((v1->x - v0->x) * (cy - v0->y)), e2d = _mm_set1_ps(v1->y - v0->y), e2x = _mm_set1_ps(v0->x);
                const __m128 i0 = _mm_set1_ps(iw[0]), i1 = _mm_set1_ps(iw[1]), i2 = _mm_set1_ps(iw[2]);
                const __m128 u0 = _mm_set1_ps(uw[0]), u1 = _mm_set1_ps(uw[1]), u2 = _mm_set1_ps(uw[2]);
                const __m128 t0 = _mm_set1_ps(vw[0]), t1 = _mm_set1_ps(vw[1]), t2 = _mm_set1_ps(vw[2]);
                const __m128 z0 = _mm_set1_ps(v0->z), z1 = _mm_set1_ps(v1->z), z2 = _mm_set1_ps(v2->z);
                for (; px <= sx1; px += 4) {   /* (the last group may reach past sx1: lanes counts its pixels) */
                    const int lanes = sx1 - px < 3 ? sx1 - px + 1 : 4;
                    int out;
                    float fw0[4], fw1[4], fw2[4], fs2[4], fq[4], fiq[4], fu[4], fv[4], fz[4];
                    __m128 cx = _mm_add_ps(_mm_cvtepi32_ps(_mm_setr_epi32(px, px + 1, px + 2, px + 3)), vhalf);
                    __m128 w0 = _mm_mul_ps(_mm_sub_ps(e0k, _mm_mul_ps(e0d, _mm_sub_ps(cx, e0x))), vinv);
                    __m128 w1 = _mm_mul_ps(_mm_sub_ps(e1k, _mm_mul_ps(e1d, _mm_sub_ps(cx, e1x))), vinv);
                    __m128 w2 = _mm_sub_ps(_mm_sub_ps(vone, w0), w1);
                    __m128 s2 = _mm_mul_ps(_mm_sub_ps(e2k, _mm_mul_ps(e2d, _mm_sub_ps(cx, e2x))), vinv);
                    out = _mm_movemask_ps(_mm_or_ps(_mm_or_ps(_mm_cmplt_ps(w0, _mm_setzero_ps()), _mm_cmplt_ps(w1, _mm_setzero_ps())),
                                                    _mm_cmplt_ps(s2, _mm_setzero_ps()))) | (15 << lanes & 15);
                    if (out == 15) continue;
                    __m128 q = _mm_add_ps(_mm_add_ps(_mm_mul_ps(w0, i0), _mm_mul_ps(w1, i1)), _mm_mul_ps(w2, i2));
                    __m128 iq = _mm_div_ps(vone, q);   /* (a lane with q 0 is skipped below) */
                    _mm_storeu_ps(fw0, w0); _mm_storeu_ps(fw1, w1); _mm_storeu_ps(fw2, w2); _mm_storeu_ps(fs2, s2);
                    _mm_storeu_ps(fq, q); _mm_storeu_ps(fiq, iq);
                    _mm_storeu_ps(fu, _mm_mul_ps(_mm_add_ps(_mm_add_ps(_mm_mul_ps(w0, u0), _mm_mul_ps(w1, u1)), _mm_mul_ps(w2, u2)), iq));
                    _mm_storeu_ps(fv, _mm_mul_ps(_mm_add_ps(_mm_add_ps(_mm_mul_ps(w0, t0), _mm_mul_ps(w1, t1)), _mm_mul_ps(w2, t2)), iq));
                    _mm_storeu_ps(fz, _mm_add_ps(_mm_add_ps(_mm_mul_ps(w0, z0), _mm_mul_ps(w1, z1)), _mm_mul_ps(w2, z2)));
                    for (int l = 0; l < 4; l++) {
                        if (out >> l & 1) continue;
                        if ((fw0[l] == 0 && !tl0) || (fw1[l] == 0 && !tl1) || (fs2[l] == 0 && !tl2)) continue;
                        if (fq[l] == 0.0f) continue;
                        tri_pixel(x, px + l, py, fw0[l], fw1[l], fw2[l], fiq[l], fu[l], fv[l], fz[l], 256, same, flat_i, flat_si, sep,
                                  cw_, sw_, k);
                    }
                }
            }
#endif
            for (; px <= sx1; px++) {
                float cx = (float)px + 0.5f;
                float w0 = edge(v1->x, v1->y, v2->x, v2->y, cx, cy) * inv_area;
                float w1 = edge(v2->x, v2->y, v0->x, v0->y, cx, cy) * inv_area;
                float s2 = edge(v0->x, v0->y, v1->x, v1->y, cx, cy) * inv_area;
                float w2 = 1.0f - w0 - w1;
                float q, iq, u, vv, z;
                int fg;
                if (w0 < 0 || w1 < 0 || s2 < 0) continue;
                if ((w0 == 0 && !tl0) || (w1 == 0 && !tl1) || (s2 == 0 && !tl2)) continue;
                q = w0 * iw[0] + w1 * iw[1] + w2 * iw[2];
                if (q == 0.0f) continue;
                iq = 1.0f / q;
                u = (w0 * uw[0] + w1 * uw[1] + w2 * uw[2]) * iq;
                vv = (w0 * vw[0] + w1 * vw[1] + w2 * vw[2]) * iq;
                z = w0 * v0->z + w1 * v1->z + w2 * v2->z;
                fg = fog ? fog_i(x, (w0 * fw[0] + w1 * fw[1] + w2 * fw[2]) * iq) : 256;
                tri_pixel(x, px, py, w0, w1, w2, iq, u, vv, z, fg, same, flat_i, flat_si, sep, cw_, sw_, k);
            }
        }
    }
}

/* The states most pixels are drawn in get their own loop (K_HOT): 72% of the drawing time on the
   newgame route went to these triangles; their own loops take about 4% off it, one thread. The Mist
   Dragon's battle (2026-12-09) draws most of its pixels bilinear, depth-tested and with alpha, FIX B
   (its glows), or without separate specular or swizzling; those went through the general loop. */
static bool hot_state(const ctx *x)
{
    return x->tex && x->tfx == 0 && x->tcc && !x->dbl && x->ste &&
           !x->clear && x->fbfmt == 3 && x->fbbpp == 4 && !x->cmask && !x->amaskw && x->blend &&
           !x->fog && !x->ctest && !x->lop && x->bop == 0 &&
           ((x->bsrc == 2 && x->bdst == 3) || (x->bsrc == 10 && x->bdst == 10) || (x->bsrc == 2 && x->bdst == 10)) &&
           ((x->tfmt == 5 && x->tbpp == 8) || (x->tfmt == 4 && x->tbpp == 4) || (x->tfmt == 0 && x->tbpp == 16));
}

/* One loop for each combination of the K_ flags (pal8, plain, blend, bilinear, depth test, no alpha
   test), indexed as hot_index makes it. */
#define HOT_TRI(n, kk) static void tri_hot_##n(ctx *x, const vtx *a, const vtx *b, const vtx *c) { triangle_k(x, a, b, c, kk); }
HOT_TRI(0, K_HOT)
HOT_TRI(1, K_HOT | K_PAL8)
HOT_TRI(2, K_HOT | K_PLAIN)
HOT_TRI(3, K_HOT | K_PAL8 | K_PLAIN)
HOT_TRI(4, K_HOT | K_BLEND_ALPHA)
HOT_TRI(5, K_HOT | K_PAL8 | K_BLEND_ALPHA)
HOT_TRI(6, K_HOT | K_PLAIN | K_BLEND_ALPHA)
HOT_TRI(7, K_HOT | K_PAL8 | K_PLAIN | K_BLEND_ALPHA)
HOT_TRI(8, K_HOT | K_BLEND_AFIX)
HOT_TRI(9, K_HOT | K_PAL8 | K_BLEND_AFIX)
HOT_TRI(10, K_HOT | K_PLAIN | K_BLEND_AFIX)
HOT_TRI(11, K_HOT | K_PAL8 | K_PLAIN | K_BLEND_AFIX)
HOT_TRI(16, K_HOT | K_LIN)
HOT_TRI(17, K_HOT | K_PAL8 | K_LIN)
HOT_TRI(18, K_HOT | K_PLAIN | K_LIN)
HOT_TRI(19, K_HOT | K_PAL8 | K_PLAIN | K_LIN)
HOT_TRI(20, K_HOT | K_BLEND_ALPHA | K_LIN)
HOT_TRI(21, K_HOT | K_PAL8 | K_BLEND_ALPHA | K_LIN)
HOT_TRI(22, K_HOT | K_PLAIN | K_BLEND_ALPHA | K_LIN)
HOT_TRI(23, K_HOT | K_PAL8 | K_PLAIN | K_BLEND_ALPHA | K_LIN)
HOT_TRI(24, K_HOT | K_BLEND_AFIX | K_LIN)
HOT_TRI(25, K_HOT | K_PAL8 | K_BLEND_AFIX | K_LIN)
HOT_TRI(26, K_HOT | K_PLAIN | K_BLEND_AFIX | K_LIN)
HOT_TRI(27, K_HOT | K_PAL8 | K_PLAIN | K_BLEND_AFIX | K_LIN)
HOT_TRI(32, K_HOT | K_Z)
HOT_TRI(33, K_HOT | K_PAL8 | K_Z)
HOT_TRI(34, K_HOT | K_PLAIN | K_Z)
HOT_TRI(35, K_HOT | K_PAL8 | K_PLAIN | K_Z)
HOT_TRI(36, K_HOT | K_BLEND_ALPHA | K_Z)
HOT_TRI(37, K_HOT | K_PAL8 | K_BLEND_ALPHA | K_Z)
HOT_TRI(38, K_HOT | K_PLAIN | K_BLEND_ALPHA | K_Z)
HOT_TRI(39, K_HOT | K_PAL8 | K_PLAIN | K_BLEND_ALPHA | K_Z)
HOT_TRI(40, K_HOT | K_BLEND_AFIX | K_Z)
HOT_TRI(41, K_HOT | K_PAL8 | K_BLEND_AFIX | K_Z)
HOT_TRI(42, K_HOT | K_PLAIN | K_BLEND_AFIX | K_Z)
HOT_TRI(43, K_HOT | K_PAL8 | K_PLAIN | K_BLEND_AFIX | K_Z)
HOT_TRI(48, K_HOT | K_LIN | K_Z)
HOT_TRI(49, K_HOT | K_PAL8 | K_LIN | K_Z)
HOT_TRI(50, K_HOT | K_PLAIN | K_LIN | K_Z)
HOT_TRI(51, K_HOT | K_PAL8 | K_PLAIN | K_LIN | K_Z)
HOT_TRI(52, K_HOT | K_BLEND_ALPHA | K_LIN | K_Z)
HOT_TRI(53, K_HOT | K_PAL8 | K_BLEND_ALPHA | K_LIN | K_Z)
HOT_TRI(54, K_HOT | K_PLAIN | K_BLEND_ALPHA | K_LIN | K_Z)
HOT_TRI(55, K_HOT | K_PAL8 | K_PLAIN | K_BLEND_ALPHA | K_LIN | K_Z)
HOT_TRI(56, K_HOT | K_BLEND_AFIX | K_LIN | K_Z)
HOT_TRI(57, K_HOT | K_PAL8 | K_BLEND_AFIX | K_LIN | K_Z)
HOT_TRI(58, K_HOT | K_PLAIN | K_BLEND_AFIX | K_LIN | K_Z)
HOT_TRI(59, K_HOT | K_PAL8 | K_PLAIN | K_BLEND_AFIX | K_LIN | K_Z)
HOT_TRI(64, K_HOT | K_NOATEST)
HOT_TRI(65, K_HOT | K_PAL8 | K_NOATEST)
HOT_TRI(66, K_HOT | K_PLAIN | K_NOATEST)
HOT_TRI(67, K_HOT | K_PAL8 | K_PLAIN | K_NOATEST)
HOT_TRI(68, K_HOT | K_BLEND_ALPHA | K_NOATEST)
HOT_TRI(69, K_HOT | K_PAL8 | K_BLEND_ALPHA | K_NOATEST)
HOT_TRI(70, K_HOT | K_PLAIN | K_BLEND_ALPHA | K_NOATEST)
HOT_TRI(71, K_HOT | K_PAL8 | K_PLAIN | K_BLEND_ALPHA | K_NOATEST)
HOT_TRI(72, K_HOT | K_BLEND_AFIX | K_NOATEST)
HOT_TRI(73, K_HOT | K_PAL8 | K_BLEND_AFIX | K_NOATEST)
HOT_TRI(74, K_HOT | K_PLAIN | K_BLEND_AFIX | K_NOATEST)
HOT_TRI(75, K_HOT | K_PAL8 | K_PLAIN | K_BLEND_AFIX | K_NOATEST)
HOT_TRI(80, K_HOT | K_LIN | K_NOATEST)
HOT_TRI(81, K_HOT | K_PAL8 | K_LIN | K_NOATEST)
HOT_TRI(82, K_HOT | K_PLAIN | K_LIN | K_NOATEST)
HOT_TRI(83, K_HOT | K_PAL8 | K_PLAIN | K_LIN | K_NOATEST)
HOT_TRI(84, K_HOT | K_BLEND_ALPHA | K_LIN | K_NOATEST)
HOT_TRI(85, K_HOT | K_PAL8 | K_BLEND_ALPHA | K_LIN | K_NOATEST)
HOT_TRI(86, K_HOT | K_PLAIN | K_BLEND_ALPHA | K_LIN | K_NOATEST)
HOT_TRI(87, K_HOT | K_PAL8 | K_PLAIN | K_BLEND_ALPHA | K_LIN | K_NOATEST)
HOT_TRI(88, K_HOT | K_BLEND_AFIX | K_LIN | K_NOATEST)
HOT_TRI(89, K_HOT | K_PAL8 | K_BLEND_AFIX | K_LIN | K_NOATEST)
HOT_TRI(90, K_HOT | K_PLAIN | K_BLEND_AFIX | K_LIN | K_NOATEST)
HOT_TRI(91, K_HOT | K_PAL8 | K_PLAIN | K_BLEND_AFIX | K_LIN | K_NOATEST)
HOT_TRI(96, K_HOT | K_Z | K_NOATEST)
HOT_TRI(97, K_HOT | K_PAL8 | K_Z | K_NOATEST)
HOT_TRI(98, K_HOT | K_PLAIN | K_Z | K_NOATEST)
HOT_TRI(99, K_HOT | K_PAL8 | K_PLAIN | K_Z | K_NOATEST)
HOT_TRI(100, K_HOT | K_BLEND_ALPHA | K_Z | K_NOATEST)
HOT_TRI(101, K_HOT | K_PAL8 | K_BLEND_ALPHA | K_Z | K_NOATEST)
HOT_TRI(102, K_HOT | K_PLAIN | K_BLEND_ALPHA | K_Z | K_NOATEST)
HOT_TRI(103, K_HOT | K_PAL8 | K_PLAIN | K_BLEND_ALPHA | K_Z | K_NOATEST)
HOT_TRI(104, K_HOT | K_BLEND_AFIX | K_Z | K_NOATEST)
HOT_TRI(105, K_HOT | K_PAL8 | K_BLEND_AFIX | K_Z | K_NOATEST)
HOT_TRI(106, K_HOT | K_PLAIN | K_BLEND_AFIX | K_Z | K_NOATEST)
HOT_TRI(107, K_HOT | K_PAL8 | K_PLAIN | K_BLEND_AFIX | K_Z | K_NOATEST)
HOT_TRI(112, K_HOT | K_LIN | K_Z | K_NOATEST)
HOT_TRI(113, K_HOT | K_PAL8 | K_LIN | K_Z | K_NOATEST)
HOT_TRI(114, K_HOT | K_PLAIN | K_LIN | K_Z | K_NOATEST)
HOT_TRI(115, K_HOT | K_PAL8 | K_PLAIN | K_LIN | K_Z | K_NOATEST)
HOT_TRI(116, K_HOT | K_BLEND_ALPHA | K_LIN | K_Z | K_NOATEST)
HOT_TRI(117, K_HOT | K_PAL8 | K_BLEND_ALPHA | K_LIN | K_Z | K_NOATEST)
HOT_TRI(118, K_HOT | K_PLAIN | K_BLEND_ALPHA | K_LIN | K_Z | K_NOATEST)
HOT_TRI(119, K_HOT | K_PAL8 | K_PLAIN | K_BLEND_ALPHA | K_LIN | K_Z | K_NOATEST)
HOT_TRI(120, K_HOT | K_BLEND_AFIX | K_LIN | K_Z | K_NOATEST)
HOT_TRI(121, K_HOT | K_PAL8 | K_BLEND_AFIX | K_LIN | K_Z | K_NOATEST)
HOT_TRI(122, K_HOT | K_PLAIN | K_BLEND_AFIX | K_LIN | K_Z | K_NOATEST)
HOT_TRI(123, K_HOT | K_PAL8 | K_PLAIN | K_BLEND_AFIX | K_LIN | K_Z | K_NOATEST)
HOT_TRI(128, K_HOT | K_T565)
HOT_TRI(130, K_HOT | K_PLAIN | K_T565)
HOT_TRI(132, K_HOT | K_BLEND_ALPHA | K_T565)
HOT_TRI(134, K_HOT | K_PLAIN | K_BLEND_ALPHA | K_T565)
HOT_TRI(136, K_HOT | K_BLEND_AFIX | K_T565)
HOT_TRI(138, K_HOT | K_PLAIN | K_BLEND_AFIX | K_T565)
HOT_TRI(144, K_HOT | K_LIN | K_T565)
HOT_TRI(146, K_HOT | K_PLAIN | K_LIN | K_T565)
HOT_TRI(148, K_HOT | K_BLEND_ALPHA | K_LIN | K_T565)
HOT_TRI(150, K_HOT | K_PLAIN | K_BLEND_ALPHA | K_LIN | K_T565)
HOT_TRI(152, K_HOT | K_BLEND_AFIX | K_LIN | K_T565)
HOT_TRI(154, K_HOT | K_PLAIN | K_BLEND_AFIX | K_LIN | K_T565)
HOT_TRI(160, K_HOT | K_Z | K_T565)
HOT_TRI(162, K_HOT | K_PLAIN | K_Z | K_T565)
HOT_TRI(164, K_HOT | K_BLEND_ALPHA | K_Z | K_T565)
HOT_TRI(166, K_HOT | K_PLAIN | K_BLEND_ALPHA | K_Z | K_T565)
HOT_TRI(168, K_HOT | K_BLEND_AFIX | K_Z | K_T565)
HOT_TRI(170, K_HOT | K_PLAIN | K_BLEND_AFIX | K_Z | K_T565)
HOT_TRI(176, K_HOT | K_LIN | K_Z | K_T565)
HOT_TRI(178, K_HOT | K_PLAIN | K_LIN | K_Z | K_T565)
HOT_TRI(180, K_HOT | K_BLEND_ALPHA | K_LIN | K_Z | K_T565)
HOT_TRI(182, K_HOT | K_PLAIN | K_BLEND_ALPHA | K_LIN | K_Z | K_T565)
HOT_TRI(184, K_HOT | K_BLEND_AFIX | K_LIN | K_Z | K_T565)
HOT_TRI(186, K_HOT | K_PLAIN | K_BLEND_AFIX | K_LIN | K_Z | K_T565)
HOT_TRI(192, K_HOT | K_NOATEST | K_T565)
HOT_TRI(194, K_HOT | K_PLAIN | K_NOATEST | K_T565)
HOT_TRI(196, K_HOT | K_BLEND_ALPHA | K_NOATEST | K_T565)
HOT_TRI(198, K_HOT | K_PLAIN | K_BLEND_ALPHA | K_NOATEST | K_T565)
HOT_TRI(200, K_HOT | K_BLEND_AFIX | K_NOATEST | K_T565)
HOT_TRI(202, K_HOT | K_PLAIN | K_BLEND_AFIX | K_NOATEST | K_T565)
HOT_TRI(208, K_HOT | K_LIN | K_NOATEST | K_T565)
HOT_TRI(210, K_HOT | K_PLAIN | K_LIN | K_NOATEST | K_T565)
HOT_TRI(212, K_HOT | K_BLEND_ALPHA | K_LIN | K_NOATEST | K_T565)
HOT_TRI(214, K_HOT | K_PLAIN | K_BLEND_ALPHA | K_LIN | K_NOATEST | K_T565)
HOT_TRI(216, K_HOT | K_BLEND_AFIX | K_LIN | K_NOATEST | K_T565)
HOT_TRI(218, K_HOT | K_PLAIN | K_BLEND_AFIX | K_LIN | K_NOATEST | K_T565)
HOT_TRI(224, K_HOT | K_Z | K_NOATEST | K_T565)
HOT_TRI(226, K_HOT | K_PLAIN | K_Z | K_NOATEST | K_T565)
HOT_TRI(228, K_HOT | K_BLEND_ALPHA | K_Z | K_NOATEST | K_T565)
HOT_TRI(230, K_HOT | K_PLAIN | K_BLEND_ALPHA | K_Z | K_NOATEST | K_T565)
HOT_TRI(232, K_HOT | K_BLEND_AFIX | K_Z | K_NOATEST | K_T565)
HOT_TRI(234, K_HOT | K_PLAIN | K_BLEND_AFIX | K_Z | K_NOATEST | K_T565)
HOT_TRI(240, K_HOT | K_LIN | K_Z | K_NOATEST | K_T565)
HOT_TRI(242, K_HOT | K_PLAIN | K_LIN | K_Z | K_NOATEST | K_T565)
HOT_TRI(244, K_HOT | K_BLEND_ALPHA | K_LIN | K_Z | K_NOATEST | K_T565)
HOT_TRI(246, K_HOT | K_PLAIN | K_BLEND_ALPHA | K_LIN | K_Z | K_NOATEST | K_T565)
HOT_TRI(248, K_HOT | K_BLEND_AFIX | K_LIN | K_Z | K_NOATEST | K_T565)
HOT_TRI(250, K_HOT | K_PLAIN | K_BLEND_AFIX | K_LIN | K_Z | K_NOATEST | K_T565)
#undef HOT_TRI

#if RW_SSE2   /* (fragment_hot knows these; fragment_k's general way draws the same) */
/* Untextured triangles with the same plain states (K_NOTEX): blended by alpha, or not at all. */
static bool flat_state(const ctx *x)
{
    return !x->tex && !x->clear && x->fbfmt == 3 && x->fbbpp == 4 && !x->cmask && !x->amaskw && !x->fog && !x->ctest && !x->lop &&
           !x->ztest && (!x->blend || (x->bop == 0 && x->bsrc == 2 && x->bdst == 3));
}

static void tri_flat_blend(ctx *x, const vtx *a, const vtx *b, const vtx *c) { triangle_k(x, a, b, c, K_HOT | K_NOTEX | K_BLEND_ALPHA); }
static void tri_flat_plain(ctx *x, const vtx *a, const vtx *b, const vtx *c) { triangle_k(x, a, b, c, K_HOT | K_NOTEX | K_NOBLEND); }
#endif

static int hot_index(const ctx *x)
{
    int blend = x->bsrc == 10 ? 0 : x->bdst == 3 ? 1 : 2;
    return (x->tfmt == 5 ? 1 : 0) | (x->tswz ? 0 : 2) | blend << 2 | (x->linear ? 16 : 0) | (x->ztest ? 32 : 0) | (x->atest ? 0 : 64) |
           (x->tfmt == 0 ? 128 : 0);
}

static void draw_triangle(ctx *x, const vtx *v0, const vtx *v1, const vtx *v2)
{
    static void (*const hot[256])(ctx *, const vtx *, const vtx *, const vtx *) = {
        tri_hot_0, tri_hot_1, tri_hot_2, tri_hot_3,
        tri_hot_4, tri_hot_5, tri_hot_6, tri_hot_7,
        tri_hot_8, tri_hot_9, tri_hot_10, tri_hot_11,
        NULL, NULL, NULL, NULL,
        tri_hot_16, tri_hot_17, tri_hot_18, tri_hot_19,
        tri_hot_20, tri_hot_21, tri_hot_22, tri_hot_23,
        tri_hot_24, tri_hot_25, tri_hot_26, tri_hot_27,
        NULL, NULL, NULL, NULL,
        tri_hot_32, tri_hot_33, tri_hot_34, tri_hot_35,
        tri_hot_36, tri_hot_37, tri_hot_38, tri_hot_39,
        tri_hot_40, tri_hot_41, tri_hot_42, tri_hot_43,
        NULL, NULL, NULL, NULL,
        tri_hot_48, tri_hot_49, tri_hot_50, tri_hot_51,
        tri_hot_52, tri_hot_53, tri_hot_54, tri_hot_55,
        tri_hot_56, tri_hot_57, tri_hot_58, tri_hot_59,
        NULL, NULL, NULL, NULL,
        tri_hot_64, tri_hot_65, tri_hot_66, tri_hot_67,
        tri_hot_68, tri_hot_69, tri_hot_70, tri_hot_71,
        tri_hot_72, tri_hot_73, tri_hot_74, tri_hot_75,
        NULL, NULL, NULL, NULL,
        tri_hot_80, tri_hot_81, tri_hot_82, tri_hot_83,
        tri_hot_84, tri_hot_85, tri_hot_86, tri_hot_87,
        tri_hot_88, tri_hot_89, tri_hot_90, tri_hot_91,
        NULL, NULL, NULL, NULL,
        tri_hot_96, tri_hot_97, tri_hot_98, tri_hot_99,
        tri_hot_100, tri_hot_101, tri_hot_102, tri_hot_103,
        tri_hot_104, tri_hot_105, tri_hot_106, tri_hot_107,
        NULL, NULL, NULL, NULL,
        tri_hot_112, tri_hot_113, tri_hot_114, tri_hot_115,
        tri_hot_116, tri_hot_117, tri_hot_118, tri_hot_119,
        tri_hot_120, tri_hot_121, tri_hot_122, tri_hot_123,
        NULL, NULL, NULL, NULL,
        tri_hot_128, NULL, tri_hot_130, NULL,
        tri_hot_132, NULL, tri_hot_134, NULL,
        tri_hot_136, NULL, tri_hot_138, NULL,
        NULL, NULL, NULL, NULL,
        tri_hot_144, NULL, tri_hot_146, NULL,
        tri_hot_148, NULL, tri_hot_150, NULL,
        tri_hot_152, NULL, tri_hot_154, NULL,
        NULL, NULL, NULL, NULL,
        tri_hot_160, NULL, tri_hot_162, NULL,
        tri_hot_164, NULL, tri_hot_166, NULL,
        tri_hot_168, NULL, tri_hot_170, NULL,
        NULL, NULL, NULL, NULL,
        tri_hot_176, NULL, tri_hot_178, NULL,
        tri_hot_180, NULL, tri_hot_182, NULL,
        tri_hot_184, NULL, tri_hot_186, NULL,
        NULL, NULL, NULL, NULL,
        tri_hot_192, NULL, tri_hot_194, NULL,
        tri_hot_196, NULL, tri_hot_198, NULL,
        tri_hot_200, NULL, tri_hot_202, NULL,
        NULL, NULL, NULL, NULL,
        tri_hot_208, NULL, tri_hot_210, NULL,
        tri_hot_212, NULL, tri_hot_214, NULL,
        tri_hot_216, NULL, tri_hot_218, NULL,
        NULL, NULL, NULL, NULL,
        tri_hot_224, NULL, tri_hot_226, NULL,
        tri_hot_228, NULL, tri_hot_230, NULL,
        tri_hot_232, NULL, tri_hot_234, NULL,
        NULL, NULL, NULL, NULL,
        tri_hot_240, NULL, tri_hot_242, NULL,
        tri_hot_244, NULL, tri_hot_246, NULL,
        tri_hot_248, NULL, tri_hot_250, NULL,
        NULL, NULL, NULL, NULL,
    };
    if (hot_state(x)) {
        hot[hot_index(x)](x, v0, v1, v2);
        return;
    }
#if RW_SSE2
    if (flat_state(x)) {
        (x->blend ? tri_flat_blend : tri_flat_plain)(x, v0, v1, v2);
        return;
    }
#endif
    triangle_k(x, v0, v1, v2, 0);
}

/* POINTS (0x00): one pixel at the vertex, its colour and texel. */
static void draw_point(ctx *x, const vtx *a)
{
    int px = (int)floorf(a->x), py = (int)floorf(a->y);
    if (px < x->sx0 || px > x->sx1 || py < x->sy0 || py > x->sy1 || !band_owns(x, py)) return;
    fragment(x, px, py, a->c, x->sep ? a->s : NULL, a->u, a->v, a->z, a->fog);
}

/* LINES (0x01) and LINE_STRIP (0x02): one pixel per step along the longer axis, the last pixel left
   out so a strip doesn't draw its joints twice. Colour (flat: the second vertex's), texture
   coordinates and depth go linearly along the line. */
static void draw_line(ctx *x, const vtx *a, const vtx *b)
{
    float dx = b->x - a->x, dy = b->y - a->y;
    int n = (int)ceilf(fmaxf(fabsf(dx), fabsf(dy)));
    if (n <= 0 || n > 4096) return;
    for (int i = 0; i < n; i++) {
        float t = (float)i / (float)n, c[4], sc[3];
        int px = (int)floorf(a->x + dx * t), py = (int)floorf(a->y + dy * t);
        if (px < x->sx0 || px > x->sx1 || py < x->sy0 || py > x->sy1 || !band_owns(x, py)) continue;
        for (int k = 0; k < 4; k++) c[k] = x->flat ? b->c[k] : a->c[k] + (b->c[k] - a->c[k]) * t;
        for (int k = 0; k < 3; k++) sc[k] = x->flat ? b->s[k] : a->s[k] + (b->s[k] - a->s[k]) * t;
        fragment(x, px, py, c, x->sep ? sc : NULL, a->u + (b->u - a->u) * t, a->v + (b->v - a->v) * t, a->z + (b->z - a->z) * t,
                 a->fog + (b->fog - a->fog) * t);
    }
}

/* Triangles behind the eye: dropped whole rather than clipped (none seen in the game yet). */
static bool tri_drawn(const raster *r, const vfmt *f, const vtx *a, const vtx *b, const vtx *c)
{
    if (!f->through) {
        if (a->w <= 0 || b->w <= 0 || c->w <= 0) return false;
        if (r->reg[0x1D] & 1) {   /* culling: CULL 0x9B = 1 keeps triangles clockwise on screen */
            float area = edge(a->x, a->y, b->x, b->y, c->x, c->y);
            bool cw = area > 0;
            if (cw != ((r->reg[0x9B] & 1) != 0)) return false;
        }
    }
    return true;
}

static bool setup(raster *r, ctx *x, const vfmt *f)
{
    psp *p = r->p;
    uint32_t fbp = PSP_VRAM_BASE | (r->reg[0x9C] & 0x1FFFF0u), zbp = PSP_VRAM_BASE | (r->reg[0x9E] & 0x1FFFF0u);
    int rows;
    memset(x, 0, sizeof *x);
    x->r = r;
    x->s = 1;
    x->tuv = 1.0f;
    x->pal = r->pal;
    x->clut = r->clut;
    x->snap = -1;
    x->band_n = 1;
    x->fbw = (int)(r->reg[0x9D] & 0x7FC);
    x->fbfmt = (int)(r->reg[0xD2] & 3);
    x->fbbpp = x->fbfmt == 3 ? 4 : 2;
    x->sx0 = (int)(r->reg[0xD4] & 0x3FF); x->sy0 = (int)(r->reg[0xD4] >> 10 & 0x3FF);
    x->sx1 = (int)(r->reg[0xD5] & 0x3FF); x->sy1 = (int)(r->reg[0xD5] >> 10 & 0x3FF);
    if (x->fbw == 0) return false;
    if (x->sx1 >= x->fbw) x->sx1 = x->fbw - 1;
    rows = x->sy1 + 1;
    x->fb = psp_ptr(p, fbp, (uint32_t)(rows * x->fbw * x->fbbpp));
    if (!x->fb) { raster_warn(r, W_FB_OUTSIDE, "a framebuffer outside VRAM"); return false; }
    x->zbw = (int)(r->reg[0x9F] & 0x7FC);
    if (x->zbw) x->zb = psp_ptr(p, zbp, (uint32_t)(rows * x->zbw * 2));

    x->clear = r->reg[0xD3] & 1;
    x->clear_flags = r->reg[0xD3] >> 8 & 7;
    if (x->clear) return true;

    x->flat = !(r->reg[0x50] & 1);
    x->sep = !f->through && (r->reg[0x17] & 1) && (r->reg[0x5E] & 1);
    x->tex = (r->reg[0x1E] & 1) && f->tc;
    if (x->tex) {
        static const int bits[8] = {16, 16, 16, 32, 4, 8, 16, 32};
        uint32_t ta = (r->reg[0xA0] & 0xFFFFF0u) | (r->reg[0xA8] & 0x0F0000u) << 8;
        uint32_t bytes;
        x->tw = 1 << (r->reg[0xB8] & 0xF);
        x->th = 1 << (r->reg[0xB8] >> 8 & 0xF);
        x->tbw = (int)(r->reg[0xA8] & 0x7FF);
        x->tfmt = (int)(r->reg[0xC3] & 0xF);
        x->tswz = (int)(r->reg[0xC2] & 1);
        if (x->tfmt > 7) {
            raster_warn(r, W_DXT, "DXT textures aren't decoded yet");
            x->tex = false;
        } else {
            if (x->tbw < x->tw) x->tbw = x->tw;
            x->tbpp = (uint32_t)bits[x->tfmt];
            x->tstride = (uint32_t)x->tbw * x->tbpp / 8;
            bytes = (uint32_t)(x->tbw * bits[x->tfmt] / 8) * (uint32_t)align_to(x->th, 8);
            x->tbase = psp_ptr(p, ta, bytes);
            if (!x->tbase) x->tbase = psp_ptr(p, ta, (uint32_t)(x->tbw * bits[x->tfmt] / 8) * (uint32_t)x->th);
            if (!x->tbase) { raster_warn(r, W_TEX_OUTSIDE, "a texture outside memory"); x->tex = false; }
        }
        x->linear = (r->reg[0xC6] >> 8 & 1) != 0;   /* magnification filter */
        x->clamp_u = r->reg[0xC7] & 1;
        x->clamp_v = r->reg[0xC7] >> 8 & 1;
        x->clutfmt = (int)(r->reg[0xC5] & 3);
        x->clutshift = (int)(r->reg[0xC5] >> 2 & 31);
        x->clutmask = (int)(r->reg[0xC5] >> 8 & 0xFF);
        x->clutstart = (int)(r->reg[0xC5] >> 16 & 31);
        /* 4-bit indices read only the first 16 entries: the battle effects change palettes on almost
           every primitive, and decoding 256 entries each time cost 10% of a scene (2026-12-09) */
        if (x->tex && (x->tfmt == 4 || x->tfmt == 5) &&
            (!r->pal_ok || r->pal_key != r->reg[0xC5] || r->pal_n < (x->tfmt == 4 ? 16 : 256))) {
            int need = x->tfmt == 4 ? 16 : 256;
            for (int i = 0; i < need; i++) r->pal[i] = clut_color(x, (uint32_t)i);   /* until the next CLUT_LOAD or format */
            r->pal_n = need;
            r->pal_key = r->reg[0xC5];
            r->pal_ok = true;
            r->clut_ver++;
        }
        x->tfx = (int)(r->reg[0xC9] & 7);
        x->tcc = (r->reg[0xC9] >> 8 & 1) != 0;
        x->dbl = (r->reg[0xC9] >> 16 & 1) != 0;
        x->env = r->reg[0xCA];
        if (r->reg[0xC0] & 3)
            raster_warn(r, W_TEX_MAP_MODE, "texture projection / environment mapping (the scaling is a guess)");
    }
    x->atest = r->reg[0x22] & 1;
    x->afunc = (int)(r->reg[0xDB] & 7);
    x->aref = (int)(r->reg[0xDB] >> 8 & 0xFF);
    x->amask = (int)(r->reg[0xDB] >> 16 & 0xFF);
    x->ztest = (r->reg[0x23] & 1) && x->zb;
    x->zfunc = (int)(r->reg[0xDE] & 7);
    x->zwrite = !(r->reg[0xE7] & 1);
    x->blend = r->reg[0x21] & 1;
    x->bsrc = (int)(r->reg[0xDF] & 15);
    x->bdst = (int)(r->reg[0xDF] >> 4 & 15);
    x->bop = (int)(r->reg[0xDF] >> 8 & 15);
    x->bfa = r->reg[0xE0];
    x->bfb = r->reg[0xE1];
    x->cmask = r->reg[0xE8] & 0xFFFFFF;
    x->amaskw = r->reg[0xE9] & 0xFF;
    x->ste = r->reg[0x24] & 1;
    if (x->ste) {
        static const int bits[4] = {0, 1, 4, 8};   /* 565 has no alpha bits, 5551 one, 4444 four */
        x->sfunc = (int)(r->reg[0xDC] & 7);
        x->sref = (int)(r->reg[0xDC] >> 8 & 0xFF);
        x->smask = (int)(r->reg[0xDC] >> 16 & 0xFF);
        x->sbits = bits[x->fbfmt];
        for (int i = 0; i < 3; i++) x->sop[i] = (int)(r->reg[0xDD] >> (8 * i) & 7);
    }
    x->fog = !f->through && (r->reg[0x1F] & 1);
    x->fogc = r->reg[0xCF] & 0xFFFFFF;
    x->ctest = r->reg[0x27] & 1;
    x->cfunc = (int)(r->reg[0xD8] & 3);
    x->cref = r->reg[0xD9] & 0xFFFFFF;
    x->cmsk = r->reg[0xDA] & 0xFFFFFF;
    x->lop = r->reg[0x28] & 1;
    x->lopv = (int)(r->reg[0xE6] & 15);
    x->need_dst = x->blend || x->cmask || x->amaskw || x->ste || x->lop || x->fbfmt != 0;   /* fbfmt != 0: the alpha kept */
    return true;
}

/* ---- the game font (the video_game_font option) ----
   The game draws its text from fixed font sheets: an archive it unpacks at start-up (USA: to
   0x09E48B00) of 0x40-byte entries (+4 the TIM2 file's address, +0x10 its name) and seven TIM2
   pictures, "font_iwa<size>_<page>_anchi.tm2" for sizes 12, 14 and 16: 4-bit, swizzled, 512 wide,
   a white palette whose alpha is coverage. A letter is the cell of its glyph number on a size x size
   grid, row by row, carrying on over the size's pages; the character of glyph n is the n-th of a
   UTF-8 string in the game's program ("0123456789abc...", USA 0x08A6CB30). Above 1x, a primitive
   textured with a sheet reads a copy twice the size instead, each cell's letter drawn again with
   r->font: as high as the game's (its "H", "あ", "ア" or "田"), centred on the game's own ink in the
   cell (narrowed if wider), in the sheet's own palette indices. Spacing, line breaks and the
   shadows the game adds stay the game's. Cells the font has no letter for, and empty ones, keep
   the game's pixels doubled. A few labels ("HP", "Lv") are small pictures of whole words instead:
   r->font->words knows them by their pixels, and they're drawn again the same way, white with the
   game's dark outline. DESIGN.md, "Text at 2x drawn from a new font". */
#define FONT_SHEETS 16
#define FONT_WORDS 8
#define FONT_MAX_CHARS 4096

typedef struct {
    uint32_t addr;        /* the sheet's pixels (0: a free slot) */
    int w, h;             /* 512 x 512 or 512 x 256 */
    int cell, first;      /* grid size; the glyph number of its first cell (-1: not a font sheet) */
    uint32_t pal[16];     /* the palette it was built with */
    uint8_t *src;         /* the sheet as built from (swizzled), to see it change */
    uint8_t *out;         /* the copy: 4-bit, (2w x 2h), in rows */
    uint64_t checked;     /* r->lists when last compared */
    const char *words;    /* a picture of words: their text ("HP|PV") */
    int ih;               /* its rows of pixels (its TIM2's height; the texture may be taller) */
} font_sheet;

/* How the font sits for one kind of letter: pixels to the em and the baseline in the cell, both
   at 2x, from the game's own reference letter and the font's. */
typedef struct {
    float px, base;   /* pixels to the em, baseline */
    float xs, mid;    /* digits and full-width forms: one width for all, and where the middle of the
                         font's advance box goes, so they line up as the game's do */
    bool ok;
} font_fit;

struct raster_fonts {
    font_sheet sheet[FONT_SHEETS];
    font_sheet word[FONT_WORDS];
    int next_word, next_not;
    struct { uint32_t addr; int w, h; uint64_t list; } not_words[32];   /* seen in this list, not words */
    font_fit fit[6][33];               /* by script (FONT_LATIN...) and cell size, from the sheet holding the reference letter */
    int next;
    bool table_tried;
    int nchars;
    uint32_t chars[FONT_MAX_CHARS];   /* glyph number -> code point */
};

static void fonts_free(raster *r)
{
    if (!r->fonts) return;
    for (int i = 0; i < FONT_SHEETS; i++) {
        free(r->fonts->sheet[i].src);
        free(r->fonts->sheet[i].out);
    }
    for (int i = 0; i < FONT_WORDS; i++) {
        free(r->fonts->word[i].src);
        free(r->fonts->word[i].out);
    }
    free(r->fonts);
    r->fonts = NULL;
}

/* The game's character table, found by its start in the program's memory. */
static void fonts_table(raster *r, raster_fonts *f)
{
    static const char start[] = "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ,.!?\xC2\xA1\xC2\xBF";
    const uint32_t lo = 0x08800000u, n = 0x00800000u;
    const uint8_t *m = psp_ptr(r->p, lo, n), *s = NULL;
    size_t k = sizeof start - 1;
    uint32_t at;
    f->table_tried = true;
    if (!m) return;
    for (const uint8_t *q = m; q + k < m + n; q++) {
        q = memchr(q, '0', (size_t)(m + n - k - q));
        if (!q) break;
        if (memcmp(q, start, k) == 0) { s = q; break; }
    }
    if (!s) { LOGW(SUB_GPU, "game font: the game's character table wasn't found"); return; }
    at = lo + (uint32_t)(s - m);
    while (*s && f->nchars < FONT_MAX_CHARS && s < m + n) {
        uint32_t c = *s++;
        int more = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
        c &= more == 3 ? 0x07u : more == 2 ? 0x0Fu : more == 1 ? 0x1Fu : 0x7Fu;
        while (more-- > 0 && (*s & 0xC0) == 0x80) c = c << 6 | (*s++ & 0x3Fu);
        f->chars[f->nchars++] = c;
    }
    LOGI(SUB_GPU, "game font: %d characters in the game's table at 0x%08X", f->nchars, at);
}

/* Is the texture at addr one of the font sheets? From its archive entry: the entry whose address
   is its TIM2 file's (0x40 bytes before the pixels) and whose name is "font_iwa...". */
static bool font_sheet_kind(raster *r, uint32_t addr, int *cell, int *page)
{
    const uint8_t *tim = psp_ptr(r->p, addr - 0x40u, 4), *m;
    uint32_t back = 0x00100000u, lo;
    if (!tim || memcmp(tim, "TIM2", 4) != 0) return false;
    lo = addr - 0x40u - back;
    m = psp_ptr(r->p, lo, back);
    if (!m) return false;
    for (uint32_t i = back - 0x40u; i + 0x40u <= back; i -= 4) {
        if (rd_u32(m + i) == addr - 0x40u && i >= 4 && memcmp(m + i + 0x0C, "font_iwa", 8) == 0) {
            const char *nm = (const char *)m + i + 0x14;
            int sz = 0, pg = 0;
            while (*nm >= '0' && *nm <= '9') sz = sz * 10 + (*nm++ - '0');
            if (*nm++ != '_') return false;
            while (*nm >= '0' && *nm <= '9') pg = pg * 10 + (*nm++ - '0');
            if (sz < 8 || sz > 32 || pg < 1) return false;
            *cell = sz;
            *page = pg;
            return true;
        }
        if (i < 4) break;
    }
    return false;
}

/* The ink of cell (cx, cy) of a w-wide coverage picture: its box (false when empty). */
static bool font_ink(const uint8_t *cov, int w, int x0, int y0, int n, int *ix0, int *iy0, int *ix1, int *iy1)
{
    int a = n, b = n, c = -1, d = -1;
    for (int y = 0; y < n; y++)
        for (int x = 0; x < n; x++)
            if (cov[(size_t)(y0 + y) * (size_t)w + (size_t)(x0 + x)] >= 96) {
                if (x < a) a = x;
                if (y < b) b = y;
                if (x > c) c = x;
                if (y > d) d = y;
            }
    if (c < 0) return false;
    *ix0 = a; *iy0 = b; *ix1 = c + 1; *iy1 = d + 1;
    return true;
}

/* The size of the font's ref letter against the game's in sheet s. */
static font_fit font_fit_from(raster *r, const raster_fonts *f, const font_sheet *s, const uint8_t *cov, uint32_t ref)
{
    font_fit fit = {0, 0, 1, 0, false};
    int per = s->w / s->cell, rows = s->h / s->cell;
    float fx0, fy0, fx1, fy1, adv = r->font->advance ? r->font->advance(r->font->user, ref) : -1.0f;
    if (!r->font->box(r->font->user, ref, &fx0, &fy0, &fx1, &fy1) || fy1 <= fy0 || fx1 <= fx0) return fit;
    for (int g = 0; g < per * rows; g++) {
        int n = s->first + g, ix0, iy0, ix1, iy1;
        if (n >= f->nchars || f->chars[n] != ref) continue;
        if (!font_ink(cov, s->w, (g % per) * s->cell, (g / per) * s->cell, s->cell, &ix0, &iy0, &ix1, &iy1)) return fit;
        fit.px = 2.0f * (float)(iy1 - iy0) / (fy1 - fy0);
        fit.base = 2.0f * (float)iy1 + fy0 * fit.px;
        if (ref >= 0xFF01u) fit.xs = 2.0f * (float)(ix1 - ix0) / ((fx1 - fx0) * fit.px);   /* drawn as wide as the game's */
        else if ((fx1 - fx0) * fit.px > 2.0f * (float)(ix1 - ix0 + 1)) fit.xs = 2.0f * (float)(ix1 - ix0 + 1) / ((fx1 - fx0) * fit.px);
        if (fit.xs > 1.6f) fit.xs = 1.6f;
        if (adv < 0) adv = fx0 + fx1;
        fit.mid = (float)(ix0 + ix1) - ((fx0 + fx1) * 0.5f - adv * 0.5f) * fit.px * fit.xs;
        fit.ok = true;
        return fit;
    }
    return fit;
}

enum { FONT_LATIN, FONT_HIRAGANA, FONT_KATAKANA, FONT_CJK, FONT_DIGIT, FONT_WIDE };

/* Each script is sized from one reference letter, so its letters keep the font's own proportions
   to each other (small kana stay small) at the game's size for that script. Digits and full-width
   forms (the menus' numbers) also share one width and sit by their advance boxes, as the font's
   tabular digits are designed to, so a number's digits line up. */
static int font_script(uint32_t cp)
{
    if (cp >= '0' && cp <= '9') return FONT_DIGIT;
    if (cp >= 0xFF01u && cp <= 0xFF5Eu) return FONT_WIDE;
    if (cp >= 0x3040u && cp <= 0x309Fu) return FONT_HIRAGANA;
    if (cp >= 0x30A0u && cp <= 0x30FFu) return FONT_KATAKANA;
    return cp >= 0x2E80u ? FONT_CJK : FONT_LATIN;
}

static void mt_run(raster *r, void (*fn)(void *, int), void *arg, int n);

/* One row of a sheet's cells drawn again with the font (font_build): rows are independent (each
   writes only its own rows of the copy), so they're drawn on every raster thread. */
typedef struct {
    raster *r;
    const raster_fonts *f;
    font_sheet *s;
    const uint8_t *cov, *to_index;
    const font_fit *fits;
    uint8_t *state;   /* per cell: 1 drawn with the font, 2 kept (the font lacks it) */
} font_rows;

static void font_row(void *arg, int row)
{
    const font_rows *a = arg;
    raster *r = a->r;
    const raster_fonts *f = a->f;
    font_sheet *s = a->s;
    const font_fit *fits = a->fits;
    int w = s->w, per = w / s->cell, n2 = 2 * s->cell, ow = 2 * w;
    uint8_t *mask = malloc((size_t)n2 * (size_t)n2);
    if (!mask) return;
    for (int g = row * per; g < (row + 1) * per; g++) {
        int num = s->first + g, cx = (g % per) * s->cell, cy = (g / per) * s->cell, ix0, iy0, ix1, iy1;
        uint32_t cp;
        float fx0, fy0, fx1, fy1, xs = 1.0f, inkw, want, ox, em, base;
        const font_fit *fit;
        if (num >= f->nchars) break;
        cp = f->chars[num];
        if (cp <= 0x20u || cp == 0x3000u || !font_ink(a->cov, w, cx, cy, s->cell, &ix0, &iy0, &ix1, &iy1)) continue;
        if (!r->font->box(r->font->user, cp, &fx0, &fy0, &fx1, &fy1)) {
            a->state[g] = 2;
            continue;
        }
        a->state[g] = 1;
        fit = &fits[font_script(cp)];
        if (!fit->ok) continue;
        em = fit->px;
        base = fit->base;
        if (fit == &fits[FONT_DIGIT] || fit == &fits[FONT_WIDE]) {
            /* a number's digits: one size and width, each by its advance box */
            float adv = r->font->advance ? r->font->advance(r->font->user, cp) : -1.0f;
            if (adv < 0) adv = fx0 + fx1;
            xs = fit->xs;
            ox = fit->mid - adv * 0.5f * em * xs;
        } else {
            /* any letter clearly taller or shorter than the game's: as high as the game's, on the
               same bottom edge. Kana and kanji keep the font's proportions (a bitmap font fills the
               cell with エ as with 田). */
            if (fy1 > fy0) {
                float ratio = 2.0f * (float)(iy1 - iy0) / ((fy1 - fy0) * em);
                bool ja = fit != &fits[FONT_LATIN] && fit != &fits[FONT_CJK];
                ja = ja || (cp >= 0x4E00u && cp <= 0x9FFFu);
                if (!ja && (ratio > 1.35f || ratio < 0.75f)) {
                    em *= ratio;
                    base = 2.0f * (float)iy1 + fy0 * em;
                }
            }
            inkw = (fx1 - fx0) * em;
            want = 2.0f * (float)(ix1 - ix0) + 2.0f;   /* the game's ink (a pixel of slack each side at 1x) */
            if (inkw > 0 && inkw > want) xs = want / inkw;
            ox = (float)(ix0 + ix1) - (fx0 + fx1) * 0.5f * em * xs;
        }
        memset(mask, 0, (size_t)n2 * (size_t)n2);
        r->font->paint(r->font->user, cp, em, xs, ox, base, mask, n2, n2);
        for (int y = 0; y < n2; y++) {
            uint8_t *orow = s->out + (size_t)(2 * cy + y) * (size_t)(ow / 2);
            for (int x = 0; x < n2; x++) {
                int ox2 = 2 * cx + x;
                uint8_t v = a->to_index[mask[y * n2 + x]];
                orow[ox2 / 2] = (uint8_t)((ox2 & 1) ? (orow[ox2 / 2] & 0x0F) | v << 4 : (orow[ox2 / 2] & 0xF0) | v);
            }
        }
    }
    free(mask);
}

/* Draws the copy of sheet s from its pixels px (swizzled) and palette; false when the sizes aren't
   known yet (a later page seen before the one holding "H"). */
static bool font_build(raster *r, raster_fonts *f, font_sheet *s, const uint8_t *px)
{
    int w = s->w, h = s->h, per = w / s->cell, rows = h / s->cell, ow = 2 * w, drawn = 0, kept = 0;
    char lacks[160];
    size_t nl = 0;
    uint8_t *cov = malloc((size_t)w * (size_t)h), *state = calloc((size_t)(per * rows), 1), to_index[256];
    font_fit fits[6];
    font_rows job;
    static const uint32_t refs[6] = {'H', 0x3042, 0x30A2, 0x7530, '0', 0xFF10};   /* H あ ア 田 0 ０ */
    if (!cov || !state) { free(cov); free(state); return false; }
    /* coverage in rows (PSP swizzle: 16-byte x 8-row blocks) */
    for (int blk = 0; blk < w * h / 2 / 128; blk++) {
        const uint8_t *b = px + (size_t)blk * 128;
        int bx = (blk % (w / 32)) * 32, by = (blk / (w / 32)) * 8;
        for (int y = 0; y < 8; y++)
            for (int i = 0; i < 16; i++) {
                uint8_t v = b[y * 16 + i];
                cov[(size_t)(by + y) * (size_t)w + (size_t)(bx + 2 * i)] = (uint8_t)(s->pal[v & 15] >> 24);
                cov[(size_t)(by + y) * (size_t)w + (size_t)(bx + 2 * i + 1)] = (uint8_t)(s->pal[v >> 4] >> 24);
            }
    }
    for (int a = 0; a < 256; a++) {
        int best = 0, bd = 1 << 30;
        for (int i = 0; i < 16; i++) {
            int d = (int)(s->pal[i] >> 24) - a;
            if (d < 0) d = -d;
            if (d < bd) { bd = d; best = i; }
        }
        to_index[a] = (uint8_t)best;
    }
    /* the game's pixels doubled, then each letter the font has drawn over its cell */
    for (int y = 0; y < 2 * h; y++)
        for (int x = 0; x < ow; x += 2) {
            uint8_t v = to_index[cov[(size_t)(y / 2) * (size_t)w + (size_t)(x / 2)]];
            s->out[(size_t)y * (size_t)(ow / 2) + (size_t)(x / 2)] = (uint8_t)(v | v << 4);
        }
    /* the sizes, from whichever page of this size holds the reference letters */
    for (int k = 0; k < 6; k++) {
        fits[k] = font_fit_from(r, f, s, cov, refs[k]);
        if (fits[k].ok) f->fit[k][s->cell] = fits[k];
        else fits[k] = f->fit[k][s->cell];
    }
    if (!fits[FONT_CJK].ok) fits[FONT_CJK] = fits[FONT_LATIN];
    if (!fits[FONT_LATIN].ok) fits[FONT_LATIN] = fits[FONT_CJK];
    if (!fits[FONT_HIRAGANA].ok) fits[FONT_HIRAGANA] = fits[FONT_CJK];
    if (!fits[FONT_KATAKANA].ok) fits[FONT_KATAKANA] = fits[FONT_HIRAGANA];
    if (!fits[FONT_DIGIT].ok) fits[FONT_DIGIT] = fits[FONT_LATIN];
    if (!fits[FONT_WIDE].ok) fits[FONT_WIDE] = fits[FONT_CJK];
    if (!fits[FONT_LATIN].ok) { free(cov); free(state); return false; }
    job.r = r;
    job.f = f;
    job.s = s;
    job.cov = cov;
    job.to_index = to_index;
    job.fits = fits;
    job.state = state;
    mt_run(r, font_row, &job, rows);
    for (int g = 0; g < per * rows; g++) {
        if (state[g] == 1) drawn++;
        if (state[g] != 2) continue;
        kept++;
        if (nl + 8 < sizeof lacks) nl += (size_t)snprintf(lacks + nl, sizeof lacks - nl, " U+%04X", f->chars[s->first + g]);
    }
    lacks[nl] = 0;
    LOGI(SUB_GPU, "game font: sheet at 0x%08X: %d letters drawn with the font, %d kept as the game's (the font lacks them:%s)",
         s->addr, drawn, kept, kept ? lacks : " none");
    free(cov);
    free(state);
    return true;
}

uint64_t raster_words_hash(const uint8_t *px, int w, int h)
{
    uint64_t v = 0xCBF29CE484222325ull;
    size_t n = (size_t)w * (size_t)h / 2;
    for (size_t i = 0; i < n; i++) v = (v ^ px[i]) * 0x100000001B3ull;
    v = (v ^ (uint64_t)w) * 0x100000001B3ull;
    return (v ^ (uint64_t)h) * 0x100000001B3ull;
}

/* Draws the copy of the picture of words s from its pixels px (swizzled, 32 or more wide). Its
   words sit on a grid (s->words: rows split by '/', columns by '|', over the picture's s->ih rows),
   each drawn again in its cell, set with the font's advances, as high as the game's word (the
   ink of its letters' colour: bright when the picture has any bright opaque colour, as the
   labels' white letters with dark edges, else dark, as the title menus' black lines) and as wide,
   then the game's edge in the other colour, if it has one: an outline, or a shadow down and right,
   as its pixels show (a pixel at 1x). Each pixel is the nearest of the picture's own colours. A
   word the font lacks a letter of keeps the game's pixels doubled. */
static void words_build(raster *r, font_sheet *s, const uint8_t *px)
{
    int w = s->w, h = s->h, ow = 2 * w, oh = 2 * h, ncol = 1, nrow = 1, ink_l = 0, edge_l = 255;
    uint32_t serif = s->words[0] == '~' ? RASTER_FONT_SERIF : s->words[0] == '^' ? RASTER_FONT_PLAIN :
                     s->words[0] == '*' ? RASTER_FONT_SCRIPT : 0;
    uint8_t *lit = malloc((size_t)w * (size_t)h), *dark = malloc((size_t)w * (size_t)h);
    uint8_t *fill = malloc((size_t)ow * (size_t)oh), *edge = malloc((size_t)ow * (size_t)oh);
    const char *t;
    if (!lit || !dark || !fill || !edge) goto done;
    for (t = s->words + (serif ? 1 : 0); *t && *t != '/'; t++) ncol += *t == '|';
    for (t = s->words; *t; t++) nrow += *t == '/';
    for (int i = 0; i < 16; i++)
        if ((s->pal[i] >> 24) >= 0xC0u && (s->pal[i] & 0xFFu) >= 0x80u) { ink_l = 255; edge_l = 0; }
    /* the letters' own ink and their edge (opaque, in the other colour) */
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            int i = y * w + x;
            uint32_t c = s->pal[(px[((y / 8) * (w / 32) + x / 32) * 128 + (y % 8) * 16 + (x % 32) / 2] >> (4 * (i & 1))) & 15];
            bool bright = (c & 0xFFu) >= 0x80u;
            lit[i] = bright == (ink_l != 0) ? (uint8_t)(c >> 24) : 0;
            dark[i] = bright != (ink_l != 0) && (c >> 24) >= 96u;
        }
    /* the game's pixels doubled */
    for (int y = 0; y < oh; y++)
        for (int x = 0; x < ow; x += 2) {
            int sx = x / 2, sy = y / 2, i = sy * w + sx;
            uint8_t v = (uint8_t)((px[((sy / 8) * (w / 32) + sx / 32) * 128 + (sy % 8) * 16 + (sx % 32) / 2] >> (4 * (i & 1))) & 15);
            s->out[(size_t)y * (size_t)w + (size_t)sx] = (uint8_t)(v | v << 4);
        }
    t = s->words + (serif ? 1 : 0);
    for (int cell = 0; cell < nrow * ncol; cell++) {
        const char *end = t;
        int cw = w / ncol, chh = s->ih / nrow, x0 = (cell % ncol) * cw, y0 = (cell / ncol) * chh;
        int a = cw, b = chh, c = -1, d = -1, n = 0, before = 0, after = 0, inked = 0, first = -1, last = -1, darks = 0, reach;
        float lo = 1e9f, hi = -1e9f, inkw = 0, em, xs, pen, adv[48], bx0[48], bx1[48];
        uint32_t cps[48];
        bool ok = true, shadow, edged;
        while (*end && *end != '|' && *end != '/') end++;
        for (const char *q = t; q < end && n < 48;) {
            uint32_t u = (uint8_t)*q++;
            int more = u >= 0xF0 ? 3 : u >= 0xE0 ? 2 : u >= 0xC0 ? 1 : 0;
            u &= more == 3 ? 0x07u : more == 2 ? 0x0Fu : more == 1 ? 0x1Fu : 0x7Fu;
            while (more-- > 0 && q < end && (*q & 0xC0) == 0x80) u = u << 6 | ((uint8_t)*q++ & 0x3Fu);
            cps[n++] = u | serif;
        }
        t = *end ? end + 1 : end;
        for (int y = 0; y < chh; y++)
            for (int x = 0; x < cw; x++) {
                int i = (y0 + y) * w + x0 + x;
                darks += dark[i];
                if (lit[i] < 96) continue;
                if (x < a) a = x;
                if (y < b) b = y;
                if (x > c) c = x;
                if (y > d) d = y;
                inked++;
                if (x > 0 && dark[i - 1]) before++;
                if (x + 1 < cw && dark[i + 1]) after++;
            }
        if (c < 0 || n == 0) continue;
        edged = (before + after) * 20 >= inked;
        shadow = before * 3 < after;
        /* the edge's thickness, from the game's dark runs beside the letters: 1 pixel at 1x for an
           outline, more for a glow, which then fades out */
        reach = before + after > 0 ? (2 * darks + (before + after) / 2) / (before + after) : 2;
        if (reach < 2 || shadow) reach = 2;
        if (reach > 6) reach = 6;
        /* the font's ink from the first letter's left edge to the last's right, set by advances */
        for (int k = 0; k < n && ok; k++) {
            float fx0, fy0, fx1, fy1;
            adv[k] = r->font->advance ? r->font->advance(r->font->user, cps[k]) : -1.0f;
            if (adv[k] < 0) { ok = false; break; }
            bx0[k] = bx1[k] = 0;
            if (!r->font->box(r->font->user, cps[k], &fx0, &fy0, &fx1, &fy1)) continue;   /* a space */
            bx0[k] = fx0;
            bx1[k] = fx1;
            if (fy0 < lo) lo = fy0;
            if (fy1 > hi) hi = fy1;
            if (first < 0) first = k;
            last = k;
        }
        if (!ok || first < 0 || hi <= lo) continue;
        for (int k = first; k < last; k++) inkw += adv[k];
        inkw += bx1[last] - bx0[first];
        if (inkw <= 0) continue;
        em = 2.0f * (float)(d + 1 - b) / (hi - lo);
        xs = 2.0f * (float)(c + 1 - a) / (inkw * em);
        if (xs > 1.6f) xs = 1.6f;
        pen = 2.0f * (float)(x0 + a) + (2.0f * (float)(c + 1 - a) - inkw * em * xs) * 0.5f - bx0[first] * em * xs;
        memset(fill, 0, (size_t)ow * (size_t)oh);
        for (int k = first; k <= last; k++) {
            r->font->paint(r->font->user, cps[k], em, xs, pen, 2.0f * (float)(y0 + d + 1) + lo * em, fill, ow, oh);
            pen += adv[k] * em * xs;
        }
        /* the edge: the letters grown by reach pixels (2 for 1 at 1x; a wider glow fades out), or
           moved 1 to 2 pixels down and right */
        {
            int nofs = 0, ody[169], odx[169], od2[169];   /* the neighbours that count, (2 * 6 + 1)^2 at most */
            for (int dy = -reach; dy <= reach && edged; dy++)
                for (int dx = -reach; dx <= reach; dx++) {
                    int d2 = dx * dx + dy * dy;
                    if (shadow ? (dx < 1 || dy < 1 || dx > 2 || dy > 2) : d2 > reach * reach + 1) continue;
                    ody[nofs] = dy;
                    odx[nofs] = dx;
                    od2[nofs++] = d2;
                }
            /* each pixel: the most of its neighbours' ink (faded with distance), spread from the inked ones */
            for (int y = 2 * y0; y < 2 * (y0 + chh); y++) memset(edge + y * ow + 2 * x0, 0, (size_t)(2 * cw));
            for (int yy = 2 * y0; yy < 2 * (y0 + chh); yy++)
                for (int xx = 2 * x0; xx < 2 * (x0 + cw); xx++) {
                    int f0 = fill[yy * ow + xx];
                    if (!f0) continue;
                    for (int k = 0; k < nofs; k++) {
                        int y = yy + ody[k], x = xx + odx[k], v = f0;
                        if (y < 2 * y0 || y >= 2 * (y0 + chh) || x < 2 * x0 || x >= 2 * (x0 + cw)) continue;
                        if (reach > 2 && od2[k] > 4) v = v * (reach * reach + 1 - od2[k]) / (reach * reach - 3);
                        if (v > edge[y * ow + x]) edge[y * ow + x] = (uint8_t)v;
                    }
                }
        }
        for (int y = 2 * y0; y < 2 * (y0 + chh); y++)
            for (int x = 2 * x0; x < 2 * (x0 + cw); x++) {
                int f = fill[y * ow + x], e = edge[y * ow + x], al = f > e ? f : e, best = 0, bd = 1 << 30;
                int lum = al ? (f * ink_l + (al - f) * edge_l) / al : 0;
                uint8_t *o = &s->out[(size_t)y * (size_t)w + (size_t)(x / 2)];
                for (int i = 0; i < 16; i++) {
                    int pa = (int)(s->pal[i] >> 24), pl = (int)(s->pal[i] & 0xFF), da = pa - al, dl = (pl - lum) * al / 255;
                    if (da * da + dl * dl < bd) { bd = da * da + dl * dl; best = i; }
                }
                *o = (uint8_t)((x & 1) ? (*o & 0x0F) | best << 4 : (*o & 0xF0) | best);
            }
    }
done:
    free(lit);
    free(dark);
    free(fill);
    free(edge);
}

/* The picture of words at addr ready for the 2x pass, or NULL when r->font doesn't know it. */
static font_sheet *words_get(raster *r, raster_fonts *f, const ctx *x, uint32_t addr)
{
    font_sheet *s = NULL;
    size_t bytes = (size_t)x->tw * (size_t)x->th / 2;
    const uint8_t *px = psp_ptr(r->p, addr, (uint32_t)bytes);
    const uint8_t *tim = psp_ptr(r->p, addr - 0x40u, 0x40);
    const char *words;
    int ih = x->th;
    if (!px || !r->font->words) return NULL;
    /* hashed over its own rows: past them may be its palette, or anything */
    if (tim && memcmp(tim, "TIM2", 4) == 0 && (tim[0x24] | tim[0x25] << 8) == x->tw) {
        int th = tim[0x26] | tim[0x27] << 8;
        if (th >= 8 && th <= x->th && th % 8 == 0) ih = th;
    }
    for (int i = 0; i < FONT_WORDS; i++)
        if (f->word[i].addr == addr && f->word[i].w == x->tw && f->word[i].h == x->th) { s = &f->word[i]; break; }
    if (s && s->checked == r->lists + 1 && memcmp(s->pal, x->pal, sizeof s->pal) == 0) return s;
    if (s && memcmp(s->pal, x->pal, sizeof s->pal) == 0 && memcmp(s->src, px, bytes) == 0) {
        s->checked = r->lists + 1;
        return s;
    }
    /* small textures are mostly icons: each is looked at once per display list */
    for (int i = 0; i < 32; i++)
        if (f->not_words[i].addr == addr && f->not_words[i].w == x->tw && f->not_words[i].h == x->th &&
            f->not_words[i].list == r->lists + 1) return NULL;
    words = r->font->words(r->font->user, raster_words_hash(px, x->tw, ih));
    if (!words) {
        if (s) s->addr = 0;
        f->not_words[f->next_not].addr = addr;
        f->not_words[f->next_not].w = x->tw;
        f->not_words[f->next_not].h = x->th;
        f->not_words[f->next_not].list = r->lists + 1;
        f->next_not = (f->next_not + 1) % 32;
        return NULL;
    }
    if (!s) {
        s = &f->word[f->next_word];
        f->next_word = (f->next_word + 1) % FONT_WORDS;
        free(s->src);
        free(s->out);
        memset(s, 0, sizeof *s);
        s->src = malloc(bytes);
        s->out = malloc(bytes * 4);
        if (!s->src || !s->out) { free(s->src); free(s->out); s->src = s->out = NULL; return NULL; }
        LOGI(SUB_GPU, "game font: the words \"%s\" at 0x%08X, %dx%d", words, addr, x->tw, x->th);
    }
    raster_flush(r);   /* queued primitives may read the old copy */
    s->addr = addr;
    s->w = x->tw;
    s->h = x->th;
    s->words = words;
    s->ih = ih;
    s->checked = r->lists + 1;
    memcpy(s->src, px, bytes);
    memcpy(s->pal, x->pal, sizeof s->pal);
    words_build(r, s, px);
    return s;
}

/* The sheet at addr ready for the 2x pass, or NULL when it isn't a font sheet (or can't be had). */
static font_sheet *fonts_get(raster *r, const ctx *x, uint32_t addr)
{
    raster_fonts *f = r->fonts;
    font_sheet *s = NULL;
    const uint8_t *px;
    size_t bytes;
    int cell, page;
    if (!f) {
        f = r->fonts = calloc(1, sizeof *f);
        if (!f) return NULL;
    }
    if (x->tw != 512 || x->th < 256) return words_get(r, f, x, addr);
    if (!f->table_tried) fonts_table(r, f);
    if (f->nchars == 0) return NULL;
    for (int i = 0; i < FONT_SHEETS; i++)
        if (f->sheet[i].addr == addr && f->sheet[i].w == x->tw && f->sheet[i].h == x->th) { s = &f->sheet[i]; break; }
    bytes = (size_t)x->tw * (size_t)x->th / 2;
    px = psp_ptr(r->p, addr, (uint32_t)bytes);
    if (!px) return NULL;
    if (s) {
        if (s->first < 0) return NULL;
        if (s->checked == r->lists + 1 && memcmp(s->pal, x->pal, sizeof s->pal) == 0) return s;
        s->checked = r->lists + 1;
        if (memcmp(s->pal, x->pal, sizeof s->pal) == 0 && memcmp(s->src, px, bytes) == 0) return s;
    } else {
        s = &f->sheet[f->next];
        f->next = (f->next + 1) % FONT_SHEETS;
        free(s->src);
        free(s->out);
        memset(s, 0, sizeof *s);
        s->addr = addr;
        s->w = x->tw;
        s->h = x->th;
        s->first = -1;
        s->checked = r->lists + 1;
        if (!font_sheet_kind(r, addr, &cell, &page)) return NULL;
        /* every page before this one is a full 512 x 512 sheet */
        s->cell = cell;
        s->first = (page - 1) * (512 / cell) * (512 / cell);
        s->src = malloc(bytes);
        s->out = malloc(bytes * 4);
        if (!s->src || !s->out) { s->first = -1; return NULL; }
        LOGI(SUB_GPU, "game font: sheet at 0x%08X, %dx%d, %d-pixel letters from glyph %d", addr, s->w, s->h, cell, s->first);
    }
    raster_flush(r);   /* queued primitives may read the old copy */
    memcpy(s->src, px, bytes);
    memcpy(s->pal, x->pal, sizeof s->pal);
    if (!font_build(r, f, s, px)) {
        memset(s->pal, 0, sizeof s->pal);   /* tried again with the next display list */
        return NULL;
    }
    return s;
}

/* A primitive textured with a font sheet or a picture of words: its 2x pass (h) reads the copy drawn
   with r->font. False for any other primitive. */
static bool fonts_use(raster *r, const ctx *x, ctx *h)
{
    uint32_t addr = (r->reg[0xA0] & 0xFFFFF0u) | (r->reg[0xA8] & 0x0F0000u) << 8;
    font_sheet *s;
    if (x->tfmt != 4 || !x->tswz || x->tbw != x->tw) return false;
    if (!(x->tw == 512 && (x->th == 512 || x->th == 256)) && !(x->tw >= 32 && x->tw <= 512 && x->th >= 8 && x->th <= 64)) return false;
    s = fonts_get(r, x, addr);
    if (!s) return false;
    h->tbase = s->out;
    h->tw = h->tbw = 2 * s->w;
    h->th = 2 * s->h;
    h->tstride = (uint32_t)s->w;   /* 2w texels, 4 bits each */
    h->tswz = 0;
    h->tuv = 2.0f;
    return true;
}

/* The context drawing the same primitive into the shadows (h), from the 1x one; false at 1x. */
/* A text primitive (fonts_use): the context drawing it into its target's 2x layer (h, *lay), true.
   Any other: false, with *lay the layer it draws over (NULL when none has text). */
static bool setup_hd(raster *r, const ctx *x, ctx *h, raster_hd **lay)
{
    uint32_t fbp = PSP_VRAM_BASE | (r->reg[0x9C] & 0x1FFFF0u);
    raster_hd *c;
    *lay = NULL;
    if (r->scale < 2 || !r->font || r->p->vblanks < r->p->draw_from) return false;
    if (x->tex && !x->clear) {
        *h = *x;
        if (fonts_use(r, x, h)) {
            /* the layer's text is queued with the rest (run_jobs); a new or grown layer (its memory
               moves) waits until what is queued is drawn */
            c = hd_find(r, fbp, x->fbw, x->fbbpp);
            if (!c || c->rows < (x->sy1 + 1 < 272 ? 272 : x->sy1 + 1 > 512 ? 512 : x->sy1 + 1)) {
                raster_flush(r);
                c = hd_get(r, fbp, x->fbw, x->fbbpp, x->sy1 + 1);
            } else {
                c->used = ++r->hd_tick;
            }
            if (!c) return false;
            h->s = 2;
            h->band_x2 = 1;
            h->lay = c;
            h->fb = c->px;
            h->fbw = x->fbw * 2;
            h->zb = NULL;
            h->zbw = 0;
            h->ztest = h->zwrite = false;
            h->sx0 = x->sx0 * 2; h->sy0 = x->sy0 * 2;
            h->sx1 = x->sx1 * 2 + 1; h->sy1 = x->sy1 * 2 + 1;
            h->band_n = 0;
            h->snap = -1;
            h->npix = 0;
            c->drawn = true;
            *lay = c;
            return true;
        }
    }
    c = hd_find(r, fbp, x->fbw, x->fbbpp);
    if (c && c->any) {
        c->drawn = true;
        *lay = c;
    }
    return false;
}

static void up(const ctx *h, const vtx *a, vtx *o)
{
    *o = *a;
    o->x *= (float)h->s;
    o->y *= (float)h->s;
    if (h->tuv != 1.0f) {
        o->u *= h->tuv;
        o->v *= h->tuv;
    }
}

/* ---- drawing on several threads ----

   A display list's primitives are queued and drawn together by raster_flush on up to
   RASTER_THREADS threads (the caller's one of them). The rows are cut in bands of 8; each thread
   takes the next band not yet taken and draws every queued primitive on that band's rows, in
   order (skipping those whose rows miss it), then takes another. So every pixel sees its
   primitives in the order the game sent them, as when one thread draws them all, and the picture
   is the same bit for bit. Bands are handed out as threads come free: 34 bands at 1x over 12
   threads, handed out fixed, gave some threads three and others two.
   A queued primitive keeps a copy of its context and of the palette it reads; the queue is drawn
   before anything else can see or change what it touches: the end of a list (the CPU runs next;
   the game's FINISH callback, which a PSP calls once the GE has drawn the list, comes there too, so
   drawing can't go on while the game runs), a SIGNAL or FINISH callback, a block transfer, a CLUT
   load or a texture from memory queued primitives draw into, a primitive drawing into VRAM a
   queued one reads as a texture, a new or grown 2x shadow, and a render target overlapping another
   one queued. A primitive whose texture coordinates reach the very target it draws into is drawn
   alone, on one thread (self_end). The depth buffer counts only when it is tested or cleared. */

enum { J_TRI, J_SPRITE, J_LINE, J_POINT };

/* or'ed into a job's kind: a text primitive's 2x pass into its context's layer. On each band it
   brings the layer's pixels in the job's 1x box up to date from VRAM, draws, and owns the box, so
   it sees what the primitives queued before it drew there, as when drawn at once. */
#define J_TEXT 8

typedef struct {
    uint8_t kind;
    int cx;               /* its context in the queue */
    int y0, y1;           /* rows it may draw on (a pixel or more of margin, within the scissor) */
    int bx0, bx1;         /* a text job: the 1x columns of its box (bx1 exclusive; rows y0 to y1) */
    vtx v[3];
} job;

typedef struct {
    uint32_t pal[256];
    uint8_t clut[1024];
} clut_snap;

typedef struct {
    uint32_t lo, hi, w;   /* a render target's bytes, its row width in bytes */
} target;

#define MT_TARGETS 16
#define MT_MAX_JOBS 32768

typedef struct raster_mt {
    raster *r;
    int n;                /* threads drawing, the caller's included */
    rw_thread th[RASTER_THREADS];
    rw_mutex m;
    rw_cond go, done;
    uint64_t gen;         /* bumped for each flush the helpers draw */
    int left;             /* helpers still drawing the current flush */
    int bands;            /* bands of the current flush */
    int next_band;        /* the next band a thread takes (under m) */
    int maxrow;           /* the last row a queued primitive may draw on */
    bool quit;
    uint64_t npix[RASTER_THREADS];
    ctx *ctxs;
    int nctx, cctx;
    job *jobs;
    int njob, cjob;
    clut_snap *snaps;
    int nsnap, csnap;
    uint32_t snap_ver;
    target tg[MT_TARGETS];
    int ntg;
    target rd[MT_TARGETS];   /* VRAM queued primitives read as textures (w unused) */
    int nrd;
    int job_from;            /* the first job run_jobs draws */
    int *band_at, *band_jobs;   /* each band's jobs, in order: band_jobs[band_at[b] .. band_at[b + 1]) */
    int cband_at, cband_jobs;
    bool listed;                /* this flush's bands are listed (list_bands) */
    void (*task)(void *arg, int i);   /* mt_run: work items handed out instead of bands (NULL: bands) */
    void *task_arg;
    int task_n, task_next;
} raster_mt;

static void run_jobs(raster_mt *mt, int band_i, int band_n, uint64_t *npix)
{
    ctx x;
    int cur = -1;
    bool listed = band_n > 1 && mt->listed;
    int k0 = listed ? mt->band_at[band_i] : mt->job_from, k1 = listed ? mt->band_at[band_i + 1] : mt->njob;
    memset(&x, 0, sizeof x);
    for (int k = k0; k < k1; k++) {
        int i = listed ? mt->band_jobs[k] : k;
        const job *j = &mt->jobs[i];
        if (band_n > 1 && !listed && (j->y1 < band_i << BAND_SHIFT || j->y0 >= (band_i + 1) << BAND_SHIFT)) continue;
        if (j->cx != cur) {
            *npix += x.npix;
            cur = j->cx;
            x = mt->ctxs[cur];
            if (x.snap >= 0) {
                x.pal = mt->snaps[x.snap].pal;
                x.clut = mt->snaps[x.snap].clut;
            }
            x.band_n = band_n;
            x.band_i = band_i;
            x.npix = 0;
        }
        if (j->kind & J_TEXT) {
            int y0 = j->y0, y1 = j->y1 + 1;
            if (band_n > 1) {
                if (y0 < band_i << BAND_SHIFT) y0 = band_i << BAND_SHIFT;
                if (y1 > (band_i + 1) << BAND_SHIFT) y1 = (band_i + 1) << BAND_SHIFT;
            }
            hd_sync(x.r, x.lay, j->bx0, y0, j->bx1, y1);
            switch (j->kind & ~J_TEXT) {
            case J_TRI: draw_triangle(&x, &j->v[0], &j->v[1], &j->v[2]); break;
            case J_SPRITE: draw_sprite(&x, &j->v[0], &j->v[1]); break;
            case J_LINE: draw_line(&x, &j->v[0], &j->v[1]); break;
            default: draw_point(&x, &j->v[0]); break;
            }
            hd_own(x.lay, j->bx0, y0, j->bx1, y1, hd_gen(x.r));
            continue;
        }
        switch (j->kind) {
        case J_TRI: draw_triangle(&x, &j->v[0], &j->v[1], &j->v[2]); break;
        case J_SPRITE: draw_sprite(&x, &j->v[0], &j->v[1]); break;
        case J_LINE: draw_line(&x, &j->v[0], &j->v[1]); break;
        default: draw_point(&x, &j->v[0]); break;
        }
    }
    *npix += x.npix;
}

/* Takes bands until none is left (band b is rows b * 8 to b * 8 + 7: with nb bands covering every
   row drawn, band_owns(y) is (y >> 3) == b). */
static void draw_bands(raster_mt *mt, int nb, uint64_t *npix)
{
    for (;;) {
        int b;
        rw_mutex_lock(&mt->m);
        b = mt->next_band++;
        rw_mutex_unlock(&mt->m);
        if (b >= nb) return;
        run_jobs(mt, b, nb, npix);
    }
}

static void mt_worker(void *arg)
{
    raster_mt *mt = arg;
    uint64_t seen = 0;
    int me;
    rw_mutex_lock(&mt->m);
    me = mt->left++;   /* (startup: each helper takes a number) */
    rw_mutex_unlock(&mt->m);
    for (;;) {
        int bands;
        rw_mutex_lock(&mt->m);
        while (!mt->quit && mt->gen == seen) rw_cond_wait(&mt->go, &mt->m);
        if (mt->quit) { rw_mutex_unlock(&mt->m); return; }
        seen = mt->gen;
        bands = mt->bands;
        rw_mutex_unlock(&mt->m);
        if (mt->task) {
            for (;;) {
                int i;
                rw_mutex_lock(&mt->m);
                i = mt->task_next++;
                rw_mutex_unlock(&mt->m);
                if (i >= mt->task_n) break;
                mt->task(mt->task_arg, i);
            }
        } else {
            draw_bands(mt, bands, &mt->npix[me + 1]);
        }
        rw_mutex_lock(&mt->m);
        if (--mt->left == 0) rw_cond_signal(&mt->done);
        rw_mutex_unlock(&mt->m);
    }
}

static int raster_threads(void)
{
    const char *e = getenv("RW_RASTER_THREADS");   /* development switch: 1 draws on one thread */
    int n = e && *e ? atoi(e) : rw_cpu_count();
    return n < 1 ? 1 : n > RASTER_THREADS ? RASTER_THREADS : n;
}

static raster_mt *mt_get(raster *r)
{
    raster_mt *mt = r->mt;
    int n;
    if (mt) return mt->n > 1 ? mt : NULL;
    n = r->threads > 0 ? (r->threads > RASTER_THREADS ? RASTER_THREADS : r->threads) : raster_threads();
    mt = calloc(1, sizeof *mt);
    if (!mt) return NULL;
    mt->r = r;
    mt->n = n;
    r->mt = mt;
    if (n <= 1) return NULL;
    rw_mutex_init(&mt->m);
    rw_cond_init(&mt->go);
    rw_cond_init(&mt->done);
    for (int i = 0; i < n - 1; i++) {
        if (!rw_thread_start(&mt->th[i], mt_worker, mt, "raster")) { mt->n = i + 1; break; }
    }
    /* wait until every helper has taken its number */
    rw_mutex_lock(&mt->m);
    while (mt->left < mt->n - 1) {
        rw_mutex_unlock(&mt->m);
        rw_yield();
        rw_mutex_lock(&mt->m);
    }
    mt->left = 0;
    rw_mutex_unlock(&mt->m);
    LOGI(SUB_MACHINE, "GE: drawing on %d threads", mt->n);
    return mt->n > 1 ? mt : NULL;
}

/* Lists each band's jobs from to to, in order (a job is in the bands its rows y0-y1 reach): each
   thread then reads only its band's jobs, not the whole queue per band. The battle effects queue up
   to 32768 small triangles at a time, and 34 bands each scanning all of them cost more than the
   drawing (2026-12-09). False without memory: run_jobs then scans. */
static bool list_bands(raster_mt *mt, int from, int to, int bands)
{
    int total = 0;
    if (mt->cband_at < bands + 1) {
        int *n = realloc(mt->band_at, (size_t)(bands + 1) * sizeof *n);
        if (!n) return false;
        mt->band_at = n;
        mt->cband_at = bands + 1;
    }
    for (int b = 0; b <= bands; b++) mt->band_at[b] = 0;
    for (int i = from; i < to; i++) {
        const job *j = &mt->jobs[i];
        int b0 = j->y0 < 0 ? 0 : j->y0 >> BAND_SHIFT, b1 = j->y1 < 0 ? -1 : j->y1 >> BAND_SHIFT;
        if (b1 > bands - 1) b1 = bands - 1;
        for (int b = b0; b <= b1; b++) mt->band_at[b + 1]++;
    }
    for (int b = 0; b < bands; b++) {
        int c = mt->band_at[b + 1];
        mt->band_at[b + 1] = total += c;
    }
    if (total > mt->cband_jobs) {
        int c = total > 2 * mt->cband_jobs ? total : 2 * mt->cband_jobs;
        int *n = realloc(mt->band_jobs, (size_t)c * sizeof *n);
        if (!n) return false;
        mt->band_jobs = n;
        mt->cband_jobs = c;
    }
    for (int i = from; i < to; i++) {
        const job *j = &mt->jobs[i];
        int b0 = j->y0 < 0 ? 0 : j->y0 >> BAND_SHIFT, b1 = j->y1 < 0 ? -1 : j->y1 >> BAND_SHIFT;
        if (b1 > bands - 1) b1 = bands - 1;
        for (int b = b0; b <= b1; b++) mt->band_jobs[mt->band_at[b]++] = i;
    }
    for (int b = bands; b > 0; b--) mt->band_at[b] = mt->band_at[b - 1];   /* (back to starts) */
    mt->band_at[0] = 0;
    return true;
}

/* Draws queued jobs from to to: on every thread, or (alone) here only. The queue stays. */
static void flush_jobs(raster *r, int from, int to, bool alone)
{
    raster_mt *mt = r->mt;
    int bands, all = mt->njob;
    if (from >= to) return;
    mt->job_from = from;
    mt->njob = to;
    bands = alone || mt->n <= 1 ? 1 : (mt->maxrow >> BAND_SHIFT) + 1;
    for (int i = 0; i < RASTER_THREADS; i++) mt->npix[i] = 0;
    if (bands > 1) {
        mt->listed = list_bands(mt, from, to, bands);
        rw_mutex_lock(&mt->m);
        mt->bands = bands;
        mt->next_band = 0;
        mt->left = mt->n - 1;
        mt->gen++;
        rw_cond_broadcast(&mt->go);
        rw_mutex_unlock(&mt->m);
        draw_bands(mt, bands, &mt->npix[0]);
    } else {
        run_jobs(mt, 0, 1, &mt->npix[0]);
    }
    if (bands > 1) {
        rw_mutex_lock(&mt->m);
        while (mt->left > 0) rw_cond_wait(&mt->done, &mt->m);
        rw_mutex_unlock(&mt->m);
        mt->listed = false;
    }
    for (int i = 0; i < RASTER_THREADS; i++) r->pixels += mt->npix[i];
    mt->job_from = 0;
    mt->njob = all;
}

/* Runs fn(arg, i) for every i below n, on every thread (the caller's too), and returns once all
   are done. The items must not depend on each other; with one thread, in order here. Only between
   flushes (the helpers are idle then). */
static void mt_run(raster *r, void (*fn)(void *, int), void *arg, int n)
{
    raster_mt *mt = mt_get(r);
    if (!mt || n < 2) {
        for (int i = 0; i < n; i++) fn(arg, i);
        return;
    }
    rw_mutex_lock(&mt->m);
    mt->task = fn;
    mt->task_arg = arg;
    mt->task_n = n;
    mt->task_next = 0;
    mt->left = mt->n - 1;
    mt->gen++;
    rw_cond_broadcast(&mt->go);
    rw_mutex_unlock(&mt->m);
    for (;;) {
        int i;
        rw_mutex_lock(&mt->m);
        i = mt->task_next++;
        rw_mutex_unlock(&mt->m);
        if (i >= n) break;
        fn(arg, i);
    }
    rw_mutex_lock(&mt->m);
    while (mt->left > 0) rw_cond_wait(&mt->done, &mt->m);
    mt->task = NULL;
    rw_mutex_unlock(&mt->m);
}

static void queue_clear(raster_mt *mt)
{
    mt->njob = mt->nctx = mt->nsnap = mt->ntg = mt->nrd = 0;
    mt->maxrow = 0;
}

/* Draws what is queued, on every thread. */
void raster_flush(raster *r)
{
    raster_mt *mt = r->mt;
    if (!mt) return;
    flush_jobs(r, 0, mt->njob, false);
    queue_clear(mt);
}

static void mt_free(raster *r)
{
    raster_mt *mt = r->mt;
    if (!mt) return;
    if (mt->n > 1) {
        rw_mutex_lock(&mt->m);
        mt->quit = true;
        rw_cond_broadcast(&mt->go);
        rw_mutex_unlock(&mt->m);
        for (int i = 0; i < mt->n - 1; i++) rw_thread_join(mt->th[i]);
    }
    free(mt->ctxs);
    free(mt->jobs);
    free(mt->snaps);
    free(mt->band_at);
    free(mt->band_jobs);
    free(mt);
    r->mt = NULL;
}

static bool overlaps(uint32_t lo, uint32_t hi, const target *t) { return lo < t->hi && t->lo < hi; }

/* Whether queued primitives draw into [lo, hi). */
static bool queued_target(const raster *r, uint32_t lo, uint32_t hi)
{
    const raster_mt *mt = r->mt;
    if (!mt || mt->njob == 0) return false;
    for (int i = 0; i < mt->ntg; i++)
        if (overlaps(lo, hi, &mt->tg[i])) return true;
    return false;
}

/* Whether queued primitives read [lo, hi) as a texture. */
static bool queued_read(const raster *r, uint32_t lo, uint32_t hi)
{
    const raster_mt *mt = r->mt;
    if (!mt || mt->njob == 0) return false;
    for (int i = 0; i < mt->nrd; i++)
        if (overlaps(lo, hi, &mt->rd[i])) return true;
    return false;
}

/* Records texture bytes queued primitives read; false when there's no room. */
static bool add_read(raster_mt *mt, uint32_t lo, uint32_t hi)
{
    for (int i = 0; i < mt->nrd; i++) {
        target *t = &mt->rd[i];
        if (lo <= t->hi && t->lo <= hi) {   /* overlapping or touching: one range */
            if (lo < t->lo) t->lo = lo;
            if (hi > t->hi) t->hi = hi;
            return true;
        }
    }
    if (mt->nrd == MT_TARGETS) return false;
    mt->rd[mt->nrd].lo = lo;
    mt->rd[mt->nrd].hi = hi;
    mt->rd[mt->nrd].w = 0;
    mt->nrd++;
    return true;
}

/* Records a render target; false when it overlaps a different queued one (or there's no room). */
static bool add_target(raster_mt *mt, uint32_t lo, uint32_t hi, uint32_t w)
{
    for (int i = 0; i < mt->ntg; i++) {
        target *t = &mt->tg[i];
        if (t->lo == lo && t->w == w) {
            if (hi > t->hi) t->hi = hi;
            return true;
        }
        if (overlaps(lo, hi, t)) return false;
    }
    if (mt->ntg == MT_TARGETS) return false;
    mt->tg[mt->ntg].lo = lo;
    mt->tg[mt->ntg].hi = hi;
    mt->tg[mt->ntg].w = w;
    mt->ntg++;
    return true;
}

static void target_of(const raster *r, const ctx *x, bool depth, uint32_t *lo, uint32_t *hi, uint32_t *w)
{
    uint32_t base = PSP_VRAM_BASE | (r->reg[depth ? 0x9E : 0x9C] & 0x1FFFF0u);
    *w = (uint32_t)(depth ? x->zbw * 2 : x->fbw * x->fbbpp);
    *lo = base;
    *hi = base + (uint32_t)(x->sy1 + 1) * *w;
}

/* Whether the depth buffer is read or written (tested, or cleared): one only set is untouched. */
static bool uses_z(const ctx *x) { return x->ztest || (x->clear && (x->clear_flags & 4) && x->zb); }

/* The texture's bytes (0, 0 without one). */
static void texture_of(const raster *r, const ctx *x, uint32_t *lo, uint32_t *hi)
{
    static const int bits[8] = {16, 16, 16, 32, 4, 8, 16, 32};
    *lo = *hi = 0;
    if (!x->tex) return;
    *lo = ((r->reg[0xA0] & 0xFFFFF0u) | (r->reg[0xA8] & 0x0F0000u) << 8) & 0x0FFFFFFFu;
    *hi = *lo + (uint32_t)(x->tbw * bits[x->tfmt] / 8) * (uint32_t)align_to(x->th, 8);
}

/* Before a primitive with context x is queued: draws the queue first when x would see or disturb
   it (x's texture is a queued target, or x draws into memory a queued primitive reads as a
   texture). Returns whether x's texture, as large as it is declared, takes in the target x draws
   into: emit_end then decides from the rows its texture coordinates reach. */
static bool before_prim(raster *r, const ctx *x)
{
    uint32_t tlo, thi, lo, hi, w, zlo = 0, zhi = 0, zw;
    bool self = false;
    if (!r->mt || r->mt->n <= 1) return false;
    texture_of(r, x, &tlo, &thi);
    target_of(r, x, false, &lo, &hi, &w);
    if (thi > tlo && tlo < hi && lo < thi) self = true;
    if (uses_z(x)) {
        target_of(r, x, true, &zlo, &zhi, &zw);
        if (thi > tlo && tlo < zhi && zlo < thi) self = true;
    }
    if (queued_read(r, lo, hi) || (uses_z(x) && queued_read(r, zlo, zhi))) raster_flush(r);
    else if (!self && thi > tlo && queued_target(r, tlo, thi)) raster_flush(r);
    return self;
}

/* Queues context x (and its shadow h), returning their numbers. */
static void queue_ctx(raster *r, const ctx *x, const ctx *h, int *xi, int *hi)
{
    raster_mt *mt = r->mt;
    uint32_t lo, top, w;
    bool ok = true;
    target_of(r, x, false, &lo, &top, &w);
    ok = add_target(mt, lo, top, w);
    if (ok && uses_z(x)) {
        target_of(r, x, true, &lo, &top, &w);
        ok = add_target(mt, lo, top, w);
    }
    if (!ok || mt->nctx + 3 > 4096) {
        raster_flush(r);
        target_of(r, x, false, &lo, &top, &w);
        add_target(mt, lo, top, w);
        if (uses_z(x)) { target_of(r, x, true, &lo, &top, &w); add_target(mt, lo, top, w); }
    }
    if (mt->nctx + 3 > mt->cctx) {
        int c = mt->cctx ? mt->cctx * 2 : 64;
        ctx *n = realloc(mt->ctxs, (size_t)c * sizeof *n);
        if (!n) { *xi = *hi = -1; return; }
        mt->ctxs = n;
        mt->cctx = c;
    }
    {
        int snap = -1;
        if (x->tex && x->tfmt >= 4) {   /* palette formats: keep a copy of the palette as it is now */
            if (mt->nsnap == 0 || mt->snap_ver != r->clut_ver) {
                if (mt->nsnap == mt->csnap) {
                    int c = mt->csnap ? mt->csnap * 2 : 8;
                    clut_snap *n = realloc(mt->snaps, (size_t)c * sizeof *n);
                    if (!n) { *xi = *hi = -1; return; }
                    mt->snaps = n;
                    mt->csnap = c;
                }
                memcpy(mt->snaps[mt->nsnap].pal, r->pal, sizeof r->pal);
                memcpy(mt->snaps[mt->nsnap].clut, r->clut, sizeof r->clut);
                mt->nsnap++;
                mt->snap_ver = r->clut_ver;
            }
            snap = mt->nsnap - 1;
        }
        mt->ctxs[mt->nctx] = *x;
        mt->ctxs[mt->nctx].snap = snap;
        *xi = mt->nctx++;
        *hi = -1;
        if (h) {
            mt->ctxs[mt->nctx] = *h;
            mt->ctxs[mt->nctx].snap = snap;
            *hi = mt->nctx++;
            if (h->linear) {   /* the same sampled nearest, for text drawn one texel to a pixel (one_to_one) */
                mt->ctxs[mt->nctx] = *h;
                mt->ctxs[mt->nctx].snap = snap;
                mt->ctxs[mt->nctx].linear = false;
                mt->nctx++;
            }
        }
    }
}

/* One primitive's drawing: queued (q) or drawn here at once. */
typedef struct {
    raster *r;
    ctx *x, *h;           /* the 1x context and, for text, the 2x layer's (else NULL) */
    raster_hd *lay;       /* the target's text layer: drawn (h) or drawn over (NULL when none) */
    bool q;
    int xi, hi;           /* queued: the contexts' numbers (hi + 1: h sampled nearest, when h is bilinear) */
    bool self;            /* the texture may take in the target (before_prim) */
    bool flush_after;     /* its texture couldn't be recorded: draw the queue at the end */
    int n0;               /* the queue's length before this primitive's jobs */
    uint32_t tlo, thi;    /* the texture's bytes as declared */
    float vmin, vmax;     /* with self: the texture rows its jobs reach */
} emitter;

static void emit_one(emitter *e, int kind, ctx *x, int ci, const vtx *a, const vtx *b, const vtx *c)
{
    if (e->q) {
        raster_mt *mt = e->r->mt;
        job *j;
        if (ci < 0) return;
        if (mt->njob == mt->cjob) {
            int n = mt->cjob ? mt->cjob * 2 : 1024;
            job *nj = realloc(mt->jobs, (size_t)n * sizeof *nj);
            if (!nj) return;
            mt->jobs = nj;
            mt->cjob = n;
        }
        j = &mt->jobs[mt->njob++];
        j->kind = (uint8_t)kind;
        j->cx = ci;
        j->v[0] = *a;
        if (b) j->v[1] = *b;
        if (c) j->v[2] = *c;
        /* (comparisons, not fminf / fmaxf: MSVC calls those, and this runs for every primitive; a NaN
           widens the range to every row either way) */
        if (e->self && x == e->x) {
            float v0 = a->v;
            if (v0 < e->vmin) e->vmin = v0;
            if (v0 > e->vmax) e->vmax = v0;
            if (b) { if (b->v < e->vmin) e->vmin = b->v; if (b->v > e->vmax) e->vmax = b->v; }
            if (c) { if (c->v < e->vmin) e->vmin = c->v; if (c->v > e->vmax) e->vmax = c->v; }
            if (a->v != a->v || (b && b->v != b->v) || (c && c->v != c->v)) e->vmin = -1e30f;   /* NaN: every row */
        }
        {
            float lo = a->y, hi = a->y;
            if (b) { if (b->y < lo || b->y != b->y) lo = b->y; if (b->y > hi || b->y != b->y) hi = b->y; }
            if (c) { if (c->y < lo || c->y != c->y) lo = c->y; if (c->y > hi || c->y != c->y) hi = c->y; }
            j->y0 = x->sy0;
            j->y1 = x->sy1;
            if (lo >= -65536.0f && hi <= 65536.0f) {   /* (not NaN) */
                int y0 = floor_i(lo) - 1, y1 = ceil_i(hi) + 1;
                if (y0 > j->y0) j->y0 = y0;
                if (y1 < j->y1) j->y1 = y1;
            }
            if (j->y1 > mt->maxrow) mt->maxrow = j->y1;
        }
        return;
    }
    switch (kind) {
    case J_TRI: draw_triangle(x, a, b, c); break;
    case J_SPRITE: draw_sprite(x, a, b); break;
    case J_LINE: draw_line(x, a, b); break;
    default: draw_point(x, a); break;
    }
}

static void draw_now(ctx *x, int kind, const vtx *a, const vtx *b, const vtx *c)
{
    switch (kind) {
    case J_TRI: draw_triangle(x, a, b, c); break;
    case J_SPRITE: draw_sprite(x, a, b); break;
    case J_LINE: draw_line(x, a, b); break;
    default: draw_point(x, a); break;
    }
}

/* The 1x pixels a primitive may touch (exclusive ends), within the scissor. */
static void prim_box(const ctx *x, const vtx *a, const vtx *b, const vtx *c, int *x0, int *y0, int *x1, int *y1)
{
    float lx = a->x, hx = a->x, ly = a->y, hy = a->y;
    if (b) { if (b->x < lx) lx = b->x; if (b->x > hx) hx = b->x; if (b->y < ly) ly = b->y; if (b->y > hy) hy = b->y; }
    if (c) { if (c->x < lx) lx = c->x; if (c->x > hx) hx = c->x; if (c->y < ly) ly = c->y; if (c->y > hy) hy = c->y; }
    *x0 = x->sx0; *y0 = x->sy0; *x1 = x->sx1 + 1; *y1 = x->sy1 + 1;
    if (lx >= -65536.0f && hx <= 65536.0f && ly >= -65536.0f && hy <= 65536.0f) {   /* (not NaN) */
        int a0 = (int)floorf(lx) - 1, a1 = (int)ceilf(hx) + 2, b0 = (int)floorf(ly) - 1, b1 = (int)ceilf(hy) + 2;
        if (a0 > *x0) *x0 = a0;
        if (a1 < *x1) *x1 = a1;
        if (b0 > *y0) *y0 = b0;
        if (b1 < *y1) *y1 = b1;
    }
}

/* Whether a sprite or triangle maps its texture one texel to a pixel, unturned (the game's text
   almost always). Its 2x pass then samples nearest: the game draws its labels with bilinear
   filtering a fraction of a pixel off the grid, which takes a sliver of the next cell's first
   column (the "P" of "PM" beside "MP", the "N" of "Niv" beside "Lv"): invisible at 1x, a faint line
   along the label at 2x. */
static bool one_to_one(int kind, const vtx *a, const vtx *b, const vtx *c)
{
    float dudx, dudy, dvdx, dvdy;
    if (kind == J_SPRITE) {
        dudx = (b->u - a->u) / (b->x - a->x);
        dvdy = (b->v - a->v) / (b->y - a->y);
        dudy = dvdx = 0.0f;
    } else if (kind == J_TRI) {
        float det = (b->x - a->x) * (c->y - a->y) - (c->x - a->x) * (b->y - a->y);
        if (det > -1e-6f && det < 1e-6f) return false;
        dudx = ((b->u - a->u) * (c->y - a->y) - (c->u - a->u) * (b->y - a->y)) / det;
        dudy = ((c->u - a->u) * (b->x - a->x) - (b->u - a->u) * (c->x - a->x)) / det;
        dvdx = ((b->v - a->v) * (c->y - a->y) - (c->v - a->v) * (b->y - a->y)) / det;
        dvdy = ((c->v - a->v) * (b->x - a->x) - (b->v - a->v) * (c->x - a->x)) / det;
    } else {
        return false;
    }
    return fabsf(fabsf(dudx) - 1.0f) < 0.01f && fabsf(fabsf(dvdy) - 1.0f) < 0.01f && fabsf(dudy) < 0.01f && fabsf(dvdx) < 0.01f;
}

/* At 1x, and text in its 2x layer too, first: over the layer's pixels in its box brought up to date
   from VRAM as the primitives before left it, which it then owns (a job on the drawing threads, or
   here at once). Anything else takes back the pixels it changes as it draws them (ctx.own). */
static void emit(emitter *e, int kind, const vtx *a, const vtx *b, const vtx *c)
{
    if (e->lay && e->h) {
        int x0, y0, x1, y1;
        bool nearest = e->h->linear && one_to_one(kind, a, b, c);   /* see one_to_one */
        vtx A, B, C;
        prim_box(e->x, a, b, c, &x0, &y0, &x1, &y1);
        memset(&B, 0, sizeof B);
        memset(&C, 0, sizeof C);
        up(e->h, a, &A);
        if (b) up(e->h, b, &B);
        if (c) up(e->h, c, &C);
        if (e->q) {
            raster_mt *mt = e->r->mt;
            job *j;
            if (e->hi >= 0 && x0 < x1 && y0 < y1) {
                if (mt->njob == mt->cjob) {
                    int n = mt->cjob ? mt->cjob * 2 : 1024;
                    job *nj = realloc(mt->jobs, (size_t)n * sizeof *nj);
                    if (!nj) return;
                    mt->jobs = nj;
                    mt->cjob = n;
                }
                j = &mt->jobs[mt->njob++];
                j->kind = (uint8_t)(kind | J_TEXT);
                j->cx = e->hi + (nearest ? 1 : 0);
                j->y0 = y0;
                j->y1 = y1 - 1;
                j->bx0 = x0;
                j->bx1 = x1;
                j->v[0] = A;
                if (b) j->v[1] = B;
                if (c) j->v[2] = C;
                if (j->y1 > mt->maxrow) mt->maxrow = j->y1;
                e->lay->any = true;
            }
        } else {
            ctx nn = *e->h;
            nn.linear = nearest ? false : nn.linear;
            nn.npix = 0;
            hd_sync(e->r, e->lay, x0, y0, x1, y1);
            draw_now(&nn, kind, &A, b ? &B : NULL, c ? &C : NULL);
            e->h->npix += nn.npix;
            hd_mark(e->lay, x0, y0, x1, y1, hd_gen(e->r));
        }
    }
    emit_one(e, kind, e->x, e->xi, a, b, c);
}

static void emit_begin(emitter *e, raster *r, ctx *x, ctx *h, raster_hd *lay, bool self)
{
    e->r = r;
    e->x = x;
    e->h = h;
    e->lay = lay;
    e->xi = e->hi = -1;
    e->q = mt_get(r) != NULL;
    e->self = self;
    e->flush_after = false;
    e->vmin = 1e30f;
    e->vmax = -1e30f;
    texture_of(r, x, &e->tlo, &e->thi);
    if (!e->q) return;
    queue_ctx(r, x, h && lay ? h : NULL, &e->xi, &e->hi);
    e->n0 = r->mt->njob;
    /* a texture in VRAM: a primitive drawing there later waits until this one is drawn */
    if (!self && e->thi > e->tlo && (e->tlo >> 24) == (PSP_VRAM_BASE >> 24) && !add_read(r->mt, e->tlo, e->thi))
        e->flush_after = true;
}

/* A primitive whose declared texture takes in its own target (the battle intro draws the whole
   framebuffer, a 512 x 512 texture at 0x04088000, shrunk into a 256 x 256 target at 0x04154000
   inside it): the rows its texture coordinates reach decide. Reading none of what is queued, it
   stays queued (its reads recorded); reading a queued target, what was queued before it is drawn
   first; reading its own target, it is then drawn alone, on one thread. */
static void self_end(emitter *e)
{
    raster *r = e->r;
    raster_mt *mt = r->mt;
    const ctx *x = e->x;
    uint32_t rlo, rhi, lo, hi, w;
    int r0 = 0, r1 = x->th - 1;
    bool own, hit = false;
    if (mt->njob <= e->n0) return;
    if (e->vmin <= e->vmax && (x->clamp_v || (e->vmin >= 0.0f && e->vmax <= (float)x->th))) {
        int a = (int)floorf(e->vmin) - 1, b = (int)ceilf(e->vmax) + 1;   /* a texel of margin (bilinear) */
        if (a > r0) r0 = a;
        if (b < r1) r1 = b;
    }
    if (x->tswz) { r0 &= ~7; r1 |= 7; }   /* swizzled: 8 rows to a block */
    rlo = e->tlo + (uint32_t)r0 * x->tstride;
    rhi = e->tlo + (uint32_t)(r1 + 1) * x->tstride;
    if (rhi > e->thi) rhi = e->thi;
    target_of(r, x, false, &lo, &hi, &w);
    own = rlo < hi && lo < rhi;
    if (uses_z(x)) {
        target_of(r, x, true, &lo, &hi, &w);
        if (rlo < hi && lo < rhi) own = true;
    }
    for (int i = 0; i < mt->ntg; i++)
        if (overlaps(rlo, rhi, &mt->tg[i])) hit = true;
    if (own || hit) {
        flush_jobs(r, 0, e->n0, false);
        flush_jobs(r, e->n0, mt->njob, own);
        queue_clear(mt);
    } else if (!add_read(mt, rlo, rhi)) {
        raster_flush(r);
    }
}

static void emit_end(emitter *e, bool self)
{
    (void)self;
    if (e->h) {
        e->r->pixels += e->h->npix;
        e->h->npix = 0;
    }
    if (e->q) {
        if (e->self) self_end(e);
        else if (e->flush_after) raster_flush(e->r);
        if (e->r->mt->njob >= MT_MAX_JOBS) raster_flush(e->r);
        return;
    }
    e->r->pixels += e->x->npix;
    e->x->npix = 0;
}

static bool drawing(const raster *r) { return r->p->vblanks >= r->p->draw_from; }

static void tri2(emitter *e, const vfmt *f, const vtx *a, const vtx *b, const vtx *c)
{
    if (drawing(e->r) && tri_drawn(e->r, f, a, b, c)) emit(e, J_TRI, a, b, c);
}

static void sprite2(emitter *e, const vtx *a, const vtx *b)
{
    if (drawing(e->r)) emit(e, J_SPRITE, a, b, NULL);
}

static void line2(emitter *e, const vfmt *f, const vtx *a, const vtx *b)
{
    if (drawing(e->r) && (f->through || (a->w > 0 && b->w > 0))) emit(e, J_LINE, a, b, NULL);
}

static void point2(emitter *e, const vfmt *f, const vtx *a)
{
    if (drawing(e->r) && (f->through || a->w > 0)) emit(e, J_POINT, a, NULL, NULL);
}

static void prim(raster *r, uint32_t arg)
{
    psp *p = r->p;
    int type = (int)(arg >> 16 & 7), count = (int)(arg & 0xFFFF);
    vfmt f;
    ctx x;
    vtx buf[3];
    const uint8_t *vb, *ib = NULL;
    int isz;
    uint32_t vbytes, maxi = 0;
    bool ok;

    vfmt_decode(&f, r->reg[0x12]);
    r->prims++;
    r->prim_kinds |= 1u << type;
    if (count == 0 || !f.pos) return;
    isz = f.idx == 1 ? 1 : f.idx == 2 ? 2 : f.idx == 3 ? 4 : 0;
    if (isz) {
        ib = psp_ptr(p, r->iaddr, (uint32_t)(count * isz));
        if (!ib) { psp_stop(p, "GE indices outside memory at 0x%08X", r->iaddr); return; }
        for (int i = 0; i < count; i++) {
            uint32_t k = isz == 1 ? ib[i] : isz == 2 ? rd_u16(ib + 2 * i) : rd_u32(ib + 4 * i);
            if (k > maxi) maxi = k;
        }
        vbytes = (maxi + 1) * (uint32_t)f.size * (uint32_t)f.nm;
    } else {
        vbytes = (uint32_t)count * (uint32_t)f.size * (uint32_t)f.nm;
    }
    vb = psp_ptr(p, r->vaddr, vbytes);
    if (!vb) { psp_stop(p, "GE vertices outside memory at 0x%08X (%u bytes)", r->vaddr, vbytes); return; }
    ok = setup(r, &x, &f);
    if (p->trace_hle)
        LOGD(SUB_MACHINE, "GE prim %d x%d vtype 0x%06X (%s) fb 0x%06X/%d fmt %d clear %d tex %d fmt %d %dx%d at 0x%06X swz %d tfx %d blend %d 0x%03X fix %06X %06X atest %d ztest %d scissor %d,%d-%d,%d",
             type, count, f.vt, f.through ? "2D" : "3D", r->reg[0x9C] & 0xFFFFFF, x.fbw, x.fbfmt, x.clear, x.tex, x.tfmt, x.tw, x.th,
             r->reg[0xA0] & 0xFFFFFF, x.tswz, x.tfx, x.blend, r->reg[0xDF] & 0xFFF, r->reg[0xE0], r->reg[0xE1], x.atest, x.ztest, x.sx0, x.sy0, x.sx1, x.sy1);

    if (ok) {
        int tw = x.tex ? x.tw : 1, th = x.tex ? x.th : 1;
        bool self = before_prim(r, &x);
        raster_hd *lay;
        ctx hx, *h = setup_hd(r, &x, &hx, &lay) ? &hx : NULL;
        emitter em;
        if (lay && !h) { x.own = lay->own; x.ownw = lay->w; x.ownh = lay->rows; x.own_gen = hd_gen(r); x.own_px = lay->px; }
        vtx first;
        memset(&first, 0, sizeof first);
        emit_begin(&em, r, &x, h, lay, self);
        for (int i = 0; i < count; i++) {
            uint32_t k = isz == 0 ? (uint32_t)i : isz == 1 ? ib[i] : isz == 2 ? rd_u16(ib + 2 * i) : rd_u32(ib + 4 * i);
            vtx cur;
            read_vertex(r, &f, vb + k * (uint32_t)f.size * (uint32_t)f.nm, tw, th, &cur);
            switch (type) {
            case 0:   /* points */
                point2(&em, &f, &cur);
                break;
            case 1:   /* lines: pairs of ends */
                if (i & 1) line2(&em, &f, &buf[0], &cur);
                else buf[0] = cur;
                break;
            case 2:   /* line strip */
                if (i >= 1) line2(&em, &f, &buf[0], &cur);
                buf[0] = cur;
                break;
            case 3:   /* triangles */
                buf[i % 3] = cur;
                if (i % 3 == 2) tri2(&em, &f, &buf[0], &buf[1], &buf[2]);
                break;
            case 4:   /* strip: alternate the winding back */
                if (i >= 2) {
                    if (i & 1) tri2(&em, &f, &buf[(i - 1) % 3], &buf[(i - 2) % 3], &cur);
                    else tri2(&em, &f, &buf[(i - 2) % 3], &buf[(i - 1) % 3], &cur);
                }
                buf[i % 3] = cur;
                break;
            case 5:   /* fan */
                if (i == 0) first = cur;
                else if (i >= 2) tri2(&em, &f, &first, &buf[(i - 1) % 3], &cur);
                buf[i % 3] = cur;
                break;
            default:  /* sprites: pairs of corners */
                if (i & 1) sprite2(&em, &buf[0], &cur);
                else buf[0] = cur;
                break;
            }
        }
        emit_end(&em, self);
    }
    if (isz) r->iaddr += (uint32_t)(count * isz);
    else r->vaddr += vbytes;
}

/* Curved surfaces: BEZIER (0x05) and SPLINE (0x06). arg bits 0-7 are the control points across
   (u), 8-15 down (v), u fastest in memory; SPLINE adds the end types in bits 16-17 (u) and
   18-19 (v): bit 0 open start, bit 1 open end (an open end passes through its last point).
   PATCHDIVISION (0x36) gives the steps per patch or span, across (bits 0-7) and down (8-15).
   BEZIER: every 4x4 block, stepping by 3, is one cubic patch. SPLINE: one cubic B-spline
   surface with a span per point past the third. The surface is blended before the transform,
   from the points as the game wrote them, then drawn as triangles. Without texture coordinates
   in the vertices the hardware makes them from the position on the surface, counted in patches
   or spans (0 to the count): the US game scales them by 1/13 for a spline of 13 spans
   (texture scale 0x49 = 0.078), so the texture still spans the surface once. */

typedef struct {
    int base;       /* first of the 4 control points */
    float w[4];     /* their weights */
    float t;        /* the patch or span number plus 0..1 within it */
    bool join;      /* connects to the previous sample */
} patch_sample;

static void bernstein(float t, float w[4])
{
    float s = 1.0f - t;
    w[0] = s * s * s;
    w[1] = 3.0f * t * s * s;
    w[2] = 3.0f * t * t * s;
    w[3] = t * t * t;
}

/* The 4 cubic B-spline weights on knot span j (t in knot[j]..knot[j+1]), points j-3..j. */
static void bspline(const float *knot, int j, float t, float w[4])
{
    float left[4], right[4];
    w[0] = 1.0f;
    for (int d = 1; d <= 3; d++) {
        float saved = 0.0f;
        left[d] = t - knot[j + 1 - d];
        right[d] = knot[j + d] - t;
        for (int k = 0; k < d; k++) {
            float den = right[k + 1] + left[d - k];
            float tmp = den != 0.0f ? w[k] / den : 0.0f;
            w[k] = saved + right[k + 1] * tmp;
            saved = left[d - k] * tmp;
        }
        w[d] = saved;
    }
}

/* The samples along one direction of n points, div steps per patch or span. */
static patch_sample *patch_axis(int n, int div, bool spline, int type, int *count)
{
    int spans = spline ? n - 3 : (n - 1) / 3, k = 0;
    patch_sample *s = malloc((size_t)spans * (size_t)(div + 1) * sizeof *s);
    float knot[256 + 4];
    if (!s) return NULL;
    if (spline) {
        for (int i = 0; i < n + 4; i++) knot[i] = (float)(i - 3);
        if (type & 1) for (int i = 0; i < 3; i++) knot[i] = 0.0f;
        if (type & 2) for (int i = n + 1; i < n + 4; i++) knot[i] = (float)(n - 3);
    }
    for (int p = 0; p < spans; p++) {
        for (int i = 0; i <= div; i++) {
            float t = (float)i / (float)div;
            if (spline && i == 0 && p > 0) continue;     /* the spans share their ends */
            s[k].t = (float)p + t;
            s[k].join = i > 0;
            if (spline) {
                s[k].base = p;
                bspline(knot, p + 3, (float)p + t, s[k].w);
            } else {
                s[k].base = 3 * p;
                bernstein(t, s[k].w);
            }
            k++;
        }
    }
    *count = k;
    return s;
}

/* One row of a patch's samples, transformed and lit (mt_run: rows on every thread). */
typedef struct {
    raster *r;
    const vfmt *f;
    const raw_vtx *cp;
    const patch_sample *au, *av;
    int nu, su, tw, th;
    vtx *grid;
} patch_rows;

static void patch_row(void *arg, int j)
{
    const patch_rows *pr = arg;
    const patch_sample *au = pr->au, *av = pr->av;
    vtx *cur = pr->grid + (size_t)j * (size_t)pr->su;
    for (int i = 0; i < pr->su; i++) {
        raw_vtx e;
        memset(&e, 0, sizeof e);
        for (int b = 0; b < 4; b++) {
            for (int a = 0; a < 4; a++) {
                const raw_vtx *c = &pr->cp[(av[j].base + b) * pr->nu + au[i].base + a];
                float w = au[i].w[a] * av[j].w[b];
                for (int k = 0; k < 3; k++) e.pos[k] += w * c->pos[k];
                for (int k = 0; k < 3; k++) e.n[k] += w * c->n[k];
                for (int k = 0; k < 4; k++) e.c[k] += w * c->c[k];
                e.u += w * c->u;
                e.v += w * c->v;
            }
        }
        if (!pr->f->tc) {
            e.u = au[i].t;
            e.v = av[j].t;
        }
        project(pr->r, pr->f, &e, pr->tw, pr->th, &cur[i]);
    }
}

/* Whether project() may run on several threads at once: spot lights warn (raster_warn writes). */
static bool project_shared(const raster *r)
{
    if (!(r->reg[0x17] & 1)) return true;
    for (int l = 0; l < 4; l++)
        if ((r->reg[0x18 + l] & 1) && (r->reg[0x5F + l] >> 8 & 3) == 2) return false;
    return true;
}

static void patch(raster *r, uint32_t arg, bool spline)
{
    psp *p = r->p;
    int nu = (int)(arg & 0xFF), nv = (int)(arg >> 8 & 0xFF), count = nu * nv;
    int ds = (int)(r->reg[0x36] & 0xFF), dt = (int)(r->reg[0x36] >> 8 & 0xFF);
    vfmt f, ft;
    ctx x;
    const uint8_t *vb, *ib = NULL;
    int isz;
    uint32_t vbytes, maxi = 0, stride;
    raw_vtx *cp;

    vfmt_decode(&f, r->reg[0x12]);
    r->prims++;
    if (count == 0 || !f.pos) return;
    if (f.through) { psp_stop(p, "GE %s with through-mode vertices (vtype 0x%06X)", spline ? "SPLINE" : "BEZIER", f.vt); return; }
    if (ds < 1) ds = 1;
    if (dt < 1) dt = 1;
    stride = (uint32_t)f.size * (uint32_t)f.nm;
    isz = f.idx == 1 ? 1 : f.idx == 2 ? 2 : f.idx == 3 ? 4 : 0;
    if (isz) {
        ib = psp_ptr(p, r->iaddr, (uint32_t)(count * isz));
        if (!ib) { psp_stop(p, "GE indices outside memory at 0x%08X", r->iaddr); return; }
        for (int i = 0; i < count; i++) {
            uint32_t k = isz == 1 ? ib[i] : isz == 2 ? rd_u16(ib + 2 * i) : rd_u32(ib + 4 * i);
            if (k > maxi) maxi = k;
        }
        vbytes = (maxi + 1) * stride;
    } else {
        vbytes = (uint32_t)count * stride;
    }
    vb = psp_ptr(p, r->vaddr, vbytes);
    if (!vb) { psp_stop(p, "GE vertices outside memory at 0x%08X (%u bytes)", r->vaddr, vbytes); return; }
    if (p->trace_hle)
        LOGD(SUB_MACHINE, "GE %s %dx%d type %u div %dx%d vtype 0x%06X prim %u", spline ? "spline" : "bezier", nu, nv,
             arg >> 16 & 0xF, ds, dt, f.vt, r->reg[0x37] & 3);
    cp = nu >= 4 && nv >= 4 ? malloc((size_t)count * sizeof *cp) : NULL;
    if (cp) {
        for (int i = 0; i < count; i++) {
            uint32_t k = isz == 0 ? (uint32_t)i : isz == 1 ? ib[i] : isz == 2 ? rd_u16(ib + 2 * i) : rd_u32(ib + 4 * i);
            read_raw(r, &f, vb + k * stride, &cp[i]);
        }
    }
    ft = f;
    if (!ft.tc) ft.tc = 3;   /* textured with the made-up coordinates */
    if (!cp) {
        /* too few points for one patch: nothing to draw */
    } else if (setup(r, &x, &ft)) {
        int tw = x.tex ? x.tw : 1, th = x.tex ? x.th : 1, su = 0, sv = 0;
        bool self = before_prim(r, &x);
        raster_hd *lay;
        ctx hx, *h = setup_hd(r, &x, &hx, &lay) ? &hx : NULL;
        emitter em;
        if (lay && !h) { x.own = lay->own; x.ownw = lay->w; x.ownh = lay->rows; x.own_gen = hd_gen(r); x.own_px = lay->px; }
        emit_begin(&em, r, &x, h, lay, self);
        if (p->trace_hle)
            LOGD(SUB_MACHINE, "GE patch tex %d fmt %d %dx%d at 0x%06X tfx %d tcc %d blend %d 0x%03X fix %06X %06X atest %d ztest %d uv scale %.3f %.3f off %.3f %.3f colour0 %.0f %.0f %.0f %.0f",
                 x.tex, x.tfmt, x.tw, x.th, r->reg[0xA0] & 0xFFFFFF, x.tfx, x.tcc, x.blend, r->reg[0xDF] & 0xFFF, r->reg[0xE0], r->reg[0xE1],
                 x.atest, x.ztest, ge_float(r->reg[0x48]), ge_float(r->reg[0x49]), ge_float(r->reg[0x4A]), ge_float(r->reg[0x4B]),
                 cp[0].c[0], cp[0].c[1], cp[0].c[2], cp[0].c[3]);
        bool flip = (r->reg[0x38] & 1) != 0;
        int pp = (int)(r->reg[0x37] & 3);   /* PATCH_PRIMITIVE (sceGuPatchPrim): 0 triangles, 1 line strips, 2 points */
        patch_sample *au = patch_axis(nu, ds, spline, (int)(arg >> 16 & 3), &su);
        patch_sample *av = patch_axis(nv, dt, spline, (int)(arg >> 18 & 3), &sv);
        /* every sample first (on every thread: each depends only on the control points), then the
           primitives in order, as before */
        vtx *grid = au && av ? malloc((size_t)su * (size_t)sv * sizeof(vtx)) : NULL;
        if (grid) {
            patch_rows pr = {r, &f, cp, au, av, nu, su, tw, th, grid};
            if (project_shared(r)) mt_run(r, patch_row, &pr, sv);
            else for (int j = 0; j < sv; j++) patch_row(&pr, j);
            for (int j = 0; j < sv; j++) {
                vtx *cur = grid + (size_t)j * (size_t)su, *prev = j ? cur - su : cur;
                if (pp != 0) {
                    /* points: every sample; lines: the grid, along u in each row and along v
                       between rows, with the same joins as the triangles */
                    for (int i = 0; i < su; i++) {
                        if (pp >= 2) point2(&em, &f, &cur[i]);
                        else {
                            if (i > 0 && au[i].join) line2(&em, &f, &cur[i - 1], &cur[i]);
                            if (j > 0 && av[j].join) line2(&em, &f, &prev[i], &cur[i]);
                        }
                    }
                    continue;
                }
                if (!av[j].join) continue;
                for (int i = 1; i < su; i++) {
                    const vtx *a = &prev[i - 1], *b = &prev[i], *c = &cur[i - 1], *d = &cur[i];
                    if (!au[i].join) continue;
                    if (flip) {
                        tri2(&em, &f, a, c, b);
                        tri2(&em, &f, b, c, d);
                    } else {
                        tri2(&em, &f, a, b, c);
                        tri2(&em, &f, b, d, c);
                    }
                }
            }
        }
        emit_end(&em, self);
        free(au);
        free(av);
        free(grid);
    }
    free(cp);
    if (isz) r->iaddr += (uint32_t)(count * isz);
    else r->vaddr += vbytes;
}

/* Where a 1x address lands in a shadow of stride w: false when it isn't in one. */
static raster_hd *hd_at(raster *r, uint32_t addr, uint32_t stride, int bpp, int *x, int *y)
{
    for (int i = 0; i < RASTER_HD_SURFS; i++) {
        raster_hd *h = &r->hd[i];
        uint32_t off;
        if (!h->px || h->bpp != bpp || (uint32_t)h->w != stride || addr < h->addr) continue;
        off = (addr - h->addr) / (uint32_t)bpp;
        if (off / stride >= (uint32_t)h->rows) continue;
        *x = (int)(off % stride);
        *y = (int)(off / stride);
        return h;
    }
    return NULL;
}

/* A block transfer into a target with a text layer: the source's layer and its text come along
   when it has one, else the pixels are the 1x ones again. */
static void transfer_hd(raster *r, uint32_t src, uint32_t sw, uint32_t sx, uint32_t sy, uint32_t dst, uint32_t dw,
                        uint32_t dx, uint32_t dy, uint32_t w, uint32_t h, int bpp)
{
    int ox, oy, ix, iy;
    raster_hd *d = hd_at(r, dst, dw, bpp, &ox, &oy), *sh;
    if (!d) return;
    ox += (int)dx;
    oy += (int)dy;
    sh = hd_at(r, src, sw, bpp, &ix, &iy);
    if (sh) { ix += (int)sx; iy += (int)sy; }
    if (sh && sh->any && ix + (int)w <= sh->w && iy + (int)h <= sh->rows && ox + (int)w <= d->w && oy + (int)h <= d->rows) {
        for (uint32_t y = 0; y < h * 2u; y++)
            memmove(d->px + (((size_t)oy * 2 + y) * (size_t)(d->w * 2) + (size_t)ox * 2) * (size_t)bpp,
                    sh->px + (((size_t)iy * 2 + y) * (size_t)(sh->w * 2) + (size_t)ix * 2) * (size_t)bpp,
                    (size_t)w * 2 * (size_t)bpp);
        for (uint32_t y = 0; y < h; y++)
            memmove(d->own + ((size_t)oy + y) * (size_t)d->w + (size_t)ox, sh->own + ((size_t)iy + y) * (size_t)sh->w + (size_t)ix, w);
        d->any = true;
    } else {
        hd_mark(d, ox, oy, ox + (int)w, oy + (int)h, 0);
    }
    d->drawn = true;
}

static void transfer(raster *r)
{
    psp *p = r->p;
    uint32_t src = (r->reg[0xB2] & 0xFFFFF0u) | (r->reg[0xB3] & 0xFF0000u) << 8;
    uint32_t dst = (r->reg[0xB4] & 0xFFFFF0u) | (r->reg[0xB5] & 0xFF0000u) << 8;
    uint32_t sw = r->reg[0xB3] & 0xFFFFu, dw = r->reg[0xB5] & 0xFFFFu;
    uint32_t sx = r->reg[0xEB] & 0x3FFu, sy = r->reg[0xEB] >> 10 & 0x3FFu;
    uint32_t dx = r->reg[0xEC] & 0x3FFu, dy = r->reg[0xEC] >> 10 & 0x3FFu;
    uint32_t w = (r->reg[0xEE] & 0x3FFu) + 1, h = (r->reg[0xEE] >> 10 & 0x3FFu) + 1;
    uint32_t bpp = (r->reg[0xEA] & 1) ? 4 : 2;
    raster_flush(r);
    for (uint32_t y = 0; y < h; y++) {
        uint8_t *s = psp_ptr(p, src + ((sy + y) * sw + sx) * bpp, w * bpp);
        uint8_t *d = psp_ptr(p, dst + ((dy + y) * dw + dx) * bpp, w * bpp);
        if (!s || !d) { psp_stop(p, "GE block transfer outside memory (0x%08X -> 0x%08X, %ux%u)", src, dst, w, h); return; }
        memmove(d, s, w * bpp);
    }
    r->transfers++;
    if (r->scale > 1) transfer_hd(r, src, sw, sx, sy, dst, dw, dx, dy, w, h, (int)bpp);
}

void raster_command(raster *r, uint32_t cmd, uint32_t arg)
{
    r->reg[cmd] = arg;
    switch (cmd) {
    case 0x04: prim(r, arg); break;
    case 0x05: patch(r, arg, false); break;
    case 0x06: patch(r, arg, true); break;
    case 0x07: r->bbox_out = false; break;
    case 0x2A: r->bone_n = (int)(arg & 0x7F); break;
    case 0x2B: if (r->bone_n < 96) r->bone[r->bone_n / 12][r->bone_n % 12] = ge_float(arg); r->bone_n++; break;
    case 0x3A: r->world_n = (int)(arg & 0xF); break;
    case 0x3B: if (r->world_n < 12) r->world[r->world_n] = ge_float(arg); r->world_n++; break;
    case 0x3C: r->view_n = (int)(arg & 0xF); break;
    case 0x3D: if (r->view_n < 12) r->view[r->view_n] = ge_float(arg); r->view_n++; break;
    case 0x3E: r->proj_n = (int)(arg & 0xF); break;
    case 0x3F: if (r->proj_n < 16) r->proj[r->proj_n] = ge_float(arg); r->proj_n++; break;
    case 0x40: r->tgen_n = (int)(arg & 0xF); break;
    case 0x41: if (r->tgen_n < 12) r->tgen[r->tgen_n] = ge_float(arg); r->tgen_n++; break;
    case 0xC4: {   /* CLUT_LOAD: blocks of 32 bytes from CLUT_BUF_PTR (0xB0, upper bits in 0xB1) */
        uint32_t a = (r->reg[0xB0] & 0xFFFFF0u) | (r->reg[0xB1] & 0x0F0000u) << 8;
        uint32_t n = (arg & 0x3Fu) * 32u;
        const uint8_t *s;
        if (n > sizeof r->clut) n = sizeof r->clut;
        if (queued_target(r, a & 0x0FFFFFFFu, (a & 0x0FFFFFFFu) + n)) raster_flush(r);
        s = psp_ptr(r->p, a, n);
        if (s) memcpy(r->clut, s, n);
        r->pal_ok = false;
        r->clut_ver++;
        break;
    }
    case 0xEA: transfer(r); break;
    default: break;
    }
}
