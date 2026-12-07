#include "ui/ui_text.h"

#include "fonts/ui_fonts.h"
#ifdef RW_UI_JAPANESE
#include "fonts/ui_fonts_jp.h"   /* Noto Sans JP: the fallback for Japanese text */
#endif
#include "ui/ui_path.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define CACHE_SLOTS 4096   /* a power of two */

typedef struct {
    uint32_t key_hi, key_lo;   /* font, glyph, size and sub-pixel offset; 0, 0 when free */
    int16_t x0, y0;            /* the mask's top left, relative to the pen on the baseline */
    uint16_t w, h;
    uint8_t *mask;
} cached_glyph;

static cached_glyph cache[CACHE_SLOTS];
static int cache_used;

void ui_text_flush(void)
{
    for (int i = 0; i < CACHE_SLOTS; i++) free(cache[i].mask);
    memset(cache, 0, sizeof cache);
    cache_used = 0;
}

size_t ui_text_cache_bytes(void)
{
    size_t n = sizeof cache;
    for (int i = 0; i < CACHE_SLOTS; i++)
        if (cache[i].mask) n += (size_t)cache[i].w * cache[i].h;
    return n;
}

static uint32_t next_cp(const char **ps)
{
    const unsigned char *s = (const unsigned char *)*ps;
    uint32_t cp;
    int n;
    if (s[0] < 0x80) { cp = s[0]; n = 1; }
    else if ((s[0] & 0xE0) == 0xC0 && (s[1] & 0xC0) == 0x80) { cp = ((s[0] & 0x1Fu) << 6) | (s[1] & 0x3Fu); n = 2; }
    else if ((s[0] & 0xF0) == 0xE0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80) {
        cp = ((s[0] & 0x0Fu) << 12) | ((s[1] & 0x3Fu) << 6) | (s[2] & 0x3Fu);
        n = 3;
    } else if ((s[0] & 0xF8) == 0xF0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80 && (s[3] & 0xC0) == 0x80) {
        cp = ((s[0] & 0x07u) << 18) | ((s[1] & 0x3Fu) << 12) | ((s[2] & 0x3Fu) << 6) | (s[3] & 0x3Fu);
        n = 4;
    } else { cp = '?'; n = 1; }
    *ps += n;
    return cp;
}

static uint32_t to_upper(uint32_t cp)
{
    if ((cp >= 'a' && cp <= 'z') || (cp >= 0xE0 && cp <= 0xFE && cp != 0xF7)) return cp - 32;
    return cp;
}

/* Faces by number: the overlay's (UI_FONTS of them), then the fallback for characters they lack */
#ifdef RW_UI_JAPANESE
#define FALLBACK UI_FONTS
#endif

static const uif_face *face(int font)
{
#ifdef RW_UI_JAPANESE
    if (font == FALLBACK) return &uif_jp_faces[UIF_JP_500];
#endif
    return &uif_faces[font];
}

/* The glyph index of a character in f, or -1 (binary search; glyphs are sorted by code point). */
static int find(const uif_face *f, uint32_t cp)
{
    int lo = 0, hi = f->nglyphs - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (f->glyphs[mid].cp == cp) return mid;
        if (f->glyphs[mid].cp < cp) lo = mid + 1;
        else hi = mid - 1;
    }
    return -1;
}

/* The glyph of a character: in font, else in the fallback face (*font changes to it), else '?'. */
static int glyph_of(int *font, uint32_t cp)
{
    int gi = find(face(*font), cp);
    if (gi >= 0) return gi;
#ifdef RW_UI_JAPANESE
    if ((gi = find(face(FALLBACK), cp)) >= 0) {
        *font = FALLBACK;
        return gi;
    }
#endif
    gi = find(face(*font), '?');
    return gi >= 0 ? gi : 0;
}

static int kern_of(const uif_face *f, int a, int b)
{
    int lo = 0, hi = f->nkern - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        const uif_kern *k = &f->kern[mid];
        if (k->left == a && k->right == b) return k->adjust;
        if (k->left < a || (k->left == a && k->right < b)) lo = mid + 1;
        else hi = mid - 1;
    }
    return 0;
}

/* Rasterises a glyph at scale with its origin offset by sub (0..1) pixels to the right. */
static const cached_glyph *glyph_mask(int font, int gi, float size, int sub4)
{
    const uif_face *f = face(font);
    const uif_glyph *g = &f->glyphs[gi];
    uint32_t qsize = (uint32_t)lrintf(size * 8);
    uint32_t hi = 1u + ((uint32_t)font << 24) + (uint32_t)gi, lo = (qsize << 2) | (uint32_t)sub4;
    uint32_t h = (hi * 2654435761u) ^ (lo * 40503u);
    cached_glyph *e;
    float scale = size / (float)f->upem, sub = sub4 * 0.25f;
    ui_path p;
    int x0, y0, x1, y1;
    for (int probe = 0; probe < 16; probe++) {
        e = &cache[(h + (uint32_t)probe) & (CACHE_SLOTS - 1)];
        if (e->key_hi == hi && e->key_lo == lo) return e;
        if (e->key_hi == 0) break;
        e = NULL;
    }
    if (!e || cache_used > CACHE_SLOTS * 3 / 4) {
        ui_text_flush();
        e = &cache[h & (CACHE_SLOTS - 1)];
    }
    x0 = (int)floorf(g->xmin * scale + sub) - 1;
    x1 = (int)ceilf(g->xmax * scale + sub) + 1;
    y0 = (int)floorf(-g->ymax * scale) - 1;
    y1 = (int)ceilf(-g->ymin * scale) + 1;
    e->key_hi = hi;
    e->key_lo = lo;
    e->x0 = (int16_t)x0;
    e->y0 = (int16_t)y0;
    e->w = (uint16_t)(x1 - x0);
    e->h = (uint16_t)(y1 - y0);
    e->mask = NULL;
    cache_used++;
    if (g->npts == 0 || !ui_path_begin(&p, e->w, e->h)) return e;
    {
        const int16_t *pt = f->pts + (size_t)g->first * 2;
        const uint8_t *fl = f->flags + g->first;
        int start = 0;
#define PX(i) (pt[(i) * 2] * scale + sub - (float)x0)
#define PY(i) (-pt[(i) * 2 + 1] * scale - (float)y0)
        for (int i = 0; i < g->npts; i++) {
            if (!(fl[i] & 2)) continue;
            /* one contour: points start..i, quadratic with implied on-curve midpoints */
            {
                int n = i - start + 1, first_on = -1;
                float sx, sy;
                for (int k = 0; k < n; k++)
                    if (fl[start + k] & 1) { first_on = k; break; }
                if (first_on < 0) {   /* all off-curve: start between the first two */
                    sx = (PX(start) + PX(start + 1)) * 0.5f;
                    sy = (PY(start) + PY(start + 1)) * 0.5f;
                    first_on = 0;
                } else {
                    sx = PX(start + first_on);
                    sy = PY(start + first_on);
                }
                ui_path_move(&p, sx, sy);
                {
                    int has_ctrl = 0;
                    float cx = 0, cy = 0;
                    for (int k = 1; k <= n; k++) {
                        int idx = start + (first_on + k) % n;
                        float x = PX(idx), y = PY(idx);
                        if (fl[idx] & 1) {
                            if (has_ctrl) ui_path_quad(&p, cx, cy, x, y);
                            else ui_path_line(&p, x, y);
                            has_ctrl = 0;
                        } else {
                            if (has_ctrl) ui_path_quad(&p, cx, cy, (cx + x) * 0.5f, (cy + y) * 0.5f);
                            cx = x;
                            cy = y;
                            has_ctrl = 1;
                        }
                    }
                    if (has_ctrl) ui_path_quad(&p, cx, cy, sx, sy);
                }
            }
            start = i + 1;
        }
#undef PX
#undef PY
    }
    e->mask = malloc((size_t)e->w * e->h);
    if (e->mask) ui_path_end(&p, e->mask, 0);
    else ui_path_end(&p, NULL, 0);
    return e;
}

/* Walks a string: calls draw for each glyph with its pen position. Returns the advance. */
static float run(canvas *c, const ui_type *t, float x, float baseline, const char *s, ui_color col, float max_w)
{
    /* the pen counts from the string's own start (x's fraction): a string lands on the same
       quarter pixels wherever it is drawn, a window or a layer of it */
    float xi = floorf(x), x0 = x - xi, pen = x0;
    int prev = -1, prev_font = -1;
    while (*s) {
        uint32_t cp = next_cp(&s);
        int font = t->font, gi;
        const uif_face *f;
        float scale;
        if (t->upper) cp = to_upper(cp);
        gi = glyph_of(&font, cp);
        f = face(font);
        scale = t->size / (float)f->upem;
        if (prev >= 0 && prev_font == font) pen += kern_of(f, prev, gi) * scale;
        if (max_w > 0 && pen - x0 + f->glyphs[gi].advance * scale > max_w) break;
        if (c && f->glyphs[gi].npts) {
            float px = floorf(pen);
            int sub4 = (int)((pen - px) * 4.0f) & 3;
            const cached_glyph *g = glyph_mask(font, gi, t->size, sub4);
            if (g->mask) canvas_mask(c, g->mask, g->w, g->h, (int)xi + (int)px + g->x0, (int)lrintf(baseline) + g->y0, col);
        }
        pen += f->glyphs[gi].advance * scale + t->spacing;
        prev = gi;
        prev_font = font;
    }
    return pen - x0;
}

/* Whether the font (or the fallback face) has a glyph for every character of s (spaces and line
   breaks aside). */
bool ui_text_covers(int font, const char *s)
{
    while (*s) {
        uint32_t cp = next_cp(&s);
        int fo = font, gi;
        if (cp <= ' ' || cp == 0xA0) continue;
        gi = glyph_of(&fo, cp);
        if (face(fo)->glyphs[gi].cp != cp) return false;
    }
    return true;
}

/* The baseline in a line box: the design tool centres the font's ascent + descent in the line. */
static float baseline_of(const ui_type *t, float top)
{
    const uif_face *f = face(t->font);
    float scale = t->size / (float)f->upem;
    float content = (f->ascent - f->descent) * scale, line = t->size * (t->line > 0 ? t->line : 1.2f);
    return top + (line - content) * 0.5f + f->ascent * scale;
}

float ui_text_width(const ui_type *t, const char *s)
{
    float w = run(NULL, t, 0, 0, s, ui_rgb(0, 0, 0), 0);
    return w > 0 && t->spacing > 0 ? w - t->spacing : w;
}

float ui_text(canvas *c, const ui_type *t, float x, float top, const char *s, ui_color col)
{
    return run(c, t, x, baseline_of(t, top), s, col, 0);
}

float ui_text_fit(canvas *c, const ui_type *t, float x, float top, float max_w, const char *s, ui_color col)
{
    char buf[512];
    size_t n = strlen(s);
    if (ui_text_width(t, s) <= max_w || n >= sizeof buf - 4) return ui_text(c, t, x, top, s, col);
    memcpy(buf, s, n + 1);
    while (n > 0) {
        n--;
        while (n > 0 && ((unsigned char)buf[n] & 0xC0) == 0x80) n--;   /* whole characters */
        memcpy(buf + n, "\xE2\x80\xA6", 4);
        if (ui_text_width(t, buf) <= max_w) break;
    }
    return ui_text(c, t, x, top, buf, col);
}

/* Japanese and Chinese characters, between which a line may break as at a space */
static bool cjk(uint32_t cp)
{
    return (cp >= 0x2E80 && cp <= 0x9FFF) || (cp >= 0xF900 && cp <= 0xFAFF) || (cp >= 0xFF00 && cp <= 0xFFEF);
}

/* Characters a line doesn't start with (Japanese line-breaking rules: closing marks, small kana) */
static bool no_line_start(uint32_t cp)
{
    static const uint32_t list[] = {
        0x3001, 0x3002, 0xFF0C, 0xFF0E, 0x30FB, 0xFF1A, 0xFF1B, 0xFF1F, 0xFF01, 0x30FC, 0x2026, 0x2025,
        0xFF09, 0x300D, 0x300F, 0x3011, 0x3015, 0x3009, 0x300B, 0xFF3D, 0xFF5D, 0x301F, 0x309B, 0x309C,
        0x3041, 0x3043, 0x3045, 0x3047, 0x3049, 0x3063, 0x3083, 0x3085, 0x3087, 0x308E,
        0x30A1, 0x30A3, 0x30A5, 0x30A7, 0x30A9, 0x30C3, 0x30E3, 0x30E5, 0x30E7, 0x30EE, 0x30F5, 0x30F6,
        ')', ']', '}', ',', '.', '!', '?', ':', ';'};
    for (size_t i = 0; i < sizeof list / sizeof list[0]; i++)
        if (list[i] == cp) return true;
    return false;
}

/* The length of the word at s: up to a space or line break, or up to a place next to a Japanese
   character where the line may break (not before a character a line doesn't start with). */
static size_t word_len(const char *s)
{
    const char *p = s;
    while (*p && *p != ' ' && *p != '\n') {
        const char *q = p, *r;
        uint32_t cp = next_cp(&q), nx;
        if (!*q || *q == ' ' || *q == '\n') return (size_t)(q - s);
        r = q;
        nx = next_cp(&r);
        if ((cjk(cp) || cjk(nx)) && !no_line_start(nx)) return (size_t)(q - s);
        p = q;
    }
    return (size_t)(p - s);
}

int ui_text_wrap(canvas *c, const ui_type *t, float x, float top, float max_w, const char *s, ui_color col)
{
    char line[1024];
    int lines = 0;
    float lh = t->size * (t->line > 0 ? t->line : 1.2f);
    while (*s) {
        size_t len = 0, best = 0;
        /* the longest run of whole words that fits */
        while (s[len] && s[len] != '\n') {
            size_t end = len + word_len(s + len);
            if (end >= sizeof line) break;
            memcpy(line, s, end);
            line[end] = 0;
            if (best && ui_text_width(t, line) > max_w) break;
            best = end;
            len = end;
            while (s[len] == ' ') len++;
        }
        if (!best) best = len ? len : strlen(s) < sizeof line ? strlen(s) : sizeof line - 1;
        memcpy(line, s, best);
        line[best] = 0;
        if (c) ui_text(c, t, x, top + lh * (float)lines, line, col);
        lines++;
        s += best;
        while (*s == ' ') s++;
        if (*s == '\n') s++;
    }
    return lines;
}
