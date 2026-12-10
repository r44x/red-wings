#include "game/game_font.h"

#include "fonts/game_fonts.h"
#include "ui/ui_path.h"

#include <math.h>
#include <stddef.h>

static const uif_face *face(void) { return &uif_game_faces[UIF_GOTHIC_700]; }

static const uif_glyph *lookup(uint32_t cp)
{
    const uif_face *f = face();
    int lo = 0, hi = f->nglyphs - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (f->glyphs[mid].cp == cp) return &f->glyphs[mid];
        if (f->glyphs[mid].cp < cp) lo = mid + 1;
        else hi = mid - 1;
    }
    return NULL;
}

/* The glyph of cp, or NULL (binary search: the glyphs are sorted by code point). The game writes
   some Japanese symbols with Windows' code points (Shift-JIS as code page 932 maps them), where
   the font has them under JIS X 0208's: the same symbol. The font has no Greek, "™", "†", "‡"
   or "ĳ": those cells keep the game's own letters. */
static const uif_glyph *find(uint32_t cp)
{
    static const uint32_t alias[][2] = {
        {0xFF5E, 0x301C},   /* ～ full-width tilde: 〜 wave dash */
        {0xFF0D, 0x2212},   /* － full-width hyphen-minus: − minus */
        {0x2225, 0x2016},   /* ∥ parallel: ‖ double vertical line */
        {0x2015, 0x2014},   /* ― horizontal bar: — em dash */
        {0xFFE0, 0x00A2},   /* ￠: ¢ */
        {0xFFE1, 0x00A3},   /* ￡: £ */
        {0xFF04, 0x0024},   /* ＄: $ (drawn as wide as the game's) */
        {0x212B, 0x00C5},   /* Å angstrom: Å */
        {0x2032, 0x0027},   /* ′ prime: ' */
        {0x2033, 0x0022},   /* ″ double prime: " */
    };
    const uif_glyph *g = lookup(cp);
    for (size_t i = 0; !g && i < sizeof alias / sizeof alias[0]; i++)
        if (alias[i][0] == cp) g = lookup(alias[i][1]);
    return g;
}

static bool box(void *user, uint32_t cp, float *x0, float *y0, float *x1, float *y1)
{
    const uif_glyph *g = find(cp);
    float em = (float)face()->upem;
    (void)user;
    if (!g || g->npts == 0) return false;
    *x0 = g->xmin / em;
    *y0 = g->ymin / em;
    *x1 = g->xmax / em;
    *y1 = g->ymax / em;
    return true;
}

/* The outline of cp at px pixels to the em, xs times as wide, its origin at (ox, oy) (y down), into
   mask (w x h coverage, raised to the max of both). The contour walk is ui_text.c's: quadratic
   segments with the implied on-curve midpoints. */
static void paint(void *user, uint32_t cp, float px, float xs, float ox, float oy, uint8_t *mask, int w, int h)
{
    const uif_face *f = face();
    const uif_glyph *g = find(cp);
    float sx, sy = px / (float)f->upem;
    ui_path p;
    (void)user;
    if (!g || g->npts == 0 || !ui_path_begin(&p, w, h)) return;
    sx = sy * xs;
    {
        const int16_t *pt = f->pts + (size_t)g->first * 2;
        const uint8_t *fl = f->flags + g->first;
        int start = 0;
#define PX(i) (pt[(i) * 2] * sx + ox)
#define PY(i) (oy - pt[(i) * 2 + 1] * sy)
        for (int i = 0; i < g->npts; i++) {
            int n, first_on = -1, has_ctrl = 0;
            float x0, y0, cx = 0, cy = 0;
            if (!(fl[i] & 2)) continue;
            n = i - start + 1;
            for (int k = 0; k < n; k++)
                if (fl[start + k] & 1) { first_on = k; break; }
            if (first_on < 0) {   /* all off-curve: start between the first two */
                x0 = (PX(start) + PX(start + 1)) * 0.5f;
                y0 = (PY(start) + PY(start + 1)) * 0.5f;
                first_on = 0;
            } else {
                x0 = PX(start + first_on);
                y0 = PY(start + first_on);
            }
            ui_path_move(&p, x0, y0);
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
            if (has_ctrl) ui_path_quad(&p, cx, cy, x0, y0);
            start = i + 1;
        }
#undef PX
#undef PY
    }
    ui_path_end(&p, mask, 1);
}

/* The status screens' labels: 32x16 pictures of an English word and its French one side by side
   (the same in every version), known by raster_words_hash of their pixels. */
static const char *words(void *user, uint64_t hash)
{
    static const struct { uint64_t hash; const char *text; } known[] = {
        {0x572A827EBF1ACC80ull, "HP|PV"},
        {0xA06379853377D09Eull, "Lv|Niv"},
        {0xB5FC6C3E16DEA1ACull, "MP|PM"},
    };
    (void)user;
    for (size_t i = 0; i < sizeof known / sizeof known[0]; i++)
        if (known[i].hash == hash) return known[i].text;
    return NULL;
}

const raster_font *game_font(void)
{
    static const raster_font font = {NULL, box, paint, words};
    return &font;
}
