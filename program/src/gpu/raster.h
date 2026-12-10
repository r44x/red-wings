/* The GE's drawing state and its software rasterizer: vertices, matrices, textures, blending,
   written into VRAM. Command meanings and argument layouts from the public SDK (pspsdk
   gu/guInternal.h for the command numbers, the gu sources and pspgu.h for how each argument is
   packed) and what the game draws. */
#ifndef RW_GPU_RASTER_H
#define RW_GPU_RASTER_H

#include <stdbool.h>
#include <stdint.h>

typedef struct psp psp;
typedef struct raster_mt raster_mt;
typedef struct raster_fonts raster_fonts;

/* A font to draw the game's letters with at 2x (gpu/raster.c, "game font"), handed in by the game
   window and the command line (game/game_font.c): the ink box of a code point in ems (y up; false
   when the font lacks it), and its outline at px pixels to the em, xs times as wide, its origin at
   (ox, oy) in a w x h coverage mask (y down), raised to the max of what is there. words: the text
   of a picture of words the game draws (a label such as "HP"), known by a hash of its pixels
   (raster_words_hash): UTF-8, its words on a grid, columns split by '|' and rows by '/' ("HP|PV"),
   a leading '~' for the serif face, '^' for the plain one or '*' for the script; or NULL. advance:
   cp's advance in ems (below 0: lacking). A code point with RASTER_FONT_SERIF, RASTER_FONT_PLAIN or
   RASTER_FONT_SCRIPT asks for that face. */
#define RASTER_FONT_SERIF 0x01000000u
#define RASTER_FONT_PLAIN 0x02000000u
#define RASTER_FONT_SCRIPT 0x04000000u
typedef struct {
    void *user;
    bool (*box)(void *user, uint32_t cp, float *x0, float *y0, float *x1, float *y1);
    void (*paint)(void *user, uint32_t cp, float px, float xs, float ox, float oy, uint8_t *mask, int w, int h);
    const char *(*words)(void *user, uint64_t hash);
    float (*advance)(void *user, uint32_t cp);
} raster_font;

/* FNV-1a over a 4-bit picture's w x h pixels (as stored, swizzled), w and h. */
uint64_t raster_words_hash(const uint8_t *px, int w, int h);

/* Most threads that draw a display list's primitives (see raster_flush). */
#define RASTER_THREADS 16

/* Internal resolution above 1x: every primitive is drawn twice, into VRAM at 1x (what the game
   reads back stays right) and into a shadow of its render target at scale x scale. */
#define RASTER_HD_SURFS 8
typedef struct {
    uint32_t addr;        /* the render target in VRAM: base, stride in pixels, bytes per pixel */
    int w, bpp, rows;     /* rows: how many the shadow covers */
    uint8_t *px;          /* (w * scale) x (rows * scale) pixels, in the target's own format */
    uint64_t used;        /* for evicting the least recently drawn */
    bool drawn;           /* drawn since the last list ended */
    bool hash_ok;
    uint64_t hash;        /* the 1x pixels the GE left (480 x 272), to see if the CPU wrote since */
} raster_hd;

typedef struct {
    psp *p;
    uint32_t reg[256];               /* the last argument of every command */
    uint32_t offset, vaddr, iaddr;
    bool bbox_out;
    float world[12], view[12], proj[16], tgen[12], bone[8][12];
    int world_n, view_n, proj_n, tgen_n, bone_n;
    uint8_t clut[1024];              /* loaded palette (CLUT_LOAD) */
    uint32_t pal[256];               /* the palette as 8-bit indices see it, decoded (pal_key: its CLUT_FORMAT) */
    uint32_t pal_key;
    bool pal_ok;
    int pal_n;                       /* entries of pal decoded: 16 (for 4-bit indices) or 256 */
    uint32_t clut_ver;               /* bumped when the CLUT or the decoded palette changes */
    uint64_t prims, transfers, pixels;
    uint32_t prim_kinds;             /* bit per primitive type seen */
    uint32_t vtypes_seen[16];
    int nvtypes;
    uint64_t warned;                 /* features drawn approximately: bit per kind, logged once */
    int scale;                       /* internal resolution: 1 or 2 */
    raster_hd hd[RASTER_HD_SURFS];
    uint64_t hd_tick;
    raster_mt *mt;                   /* queued primitives and the threads drawing them */
    const raster_font *font;         /* above 1x: the game's font sheets drawn again with this font (NULL: not) */
    raster_fonts *fonts;
    uint64_t lists;                  /* display lists done (raster_lists_done) */
    int threads;                     /* drawing threads: 0 picks (RW_RASTER_THREADS or the CPUs); set before drawing */
} raster;

void raster_init(raster *r, psp *p);
void raster_free(raster *r);
void raster_set_scale(raster *r, int scale);
/* Draws the queued primitives: before anything outside the list processor reads or writes what
   they draw (raster_lists_done does it at the end of each list). */
void raster_flush(raster *r);
/* After each display list: remembers what the GE left in the shadowed targets. */
void raster_lists_done(raster *r);
/* The shadow of the framebuffer at addr ((w * scale) pixels a row), or NULL when there is none or
   the CPU changed the 1x picture since the GE drew it (then the 1x one is shown scaled up). */
const uint8_t *raster_hd_frame(raster *r, uint32_t addr, int w, int bpp);
/* Every command but list flow (handled by the list processor). */
void raster_command(raster *r, uint32_t cmd, uint32_t arg);

#endif
