/* The GE rasterizer (gpu/raster.c) on hand-built commands and vertices (command numbers and
   argument packing from pspsdk's gu sources and pspgu.h): the stencil test in the framebuffer's
   alpha bits, per-vertex lighting (ambient, diffuse, specular, a reversed normal, separate
   specular after the texture), the colour test, logic operations, fog, morphing, skinning, texture
   projection, curved surfaces as points and lines, and the same picture drawn on one thread and
   on several, and no gaps between triangles sharing an edge. No game data. */
#include "test.h"

#include "gpu/raster.h"
#include "machine/hle.h"

#include <stdlib.h>

#define FB 0x04000000u       /* VRAM: a 512-wide RGBA8 framebuffer */
#define VERTS 0x08900000u
#define TEX 0x08A00000u

static psp *p;

static uint32_t fl(float f)
{
    uint32_t b;
    memcpy(&b, &f, 4);
    return b >> 8;           /* the GE's 24-bit floats: the top 24 bits of an IEEE single */
}

static void cmd(raster *r, uint32_t c, uint32_t arg) { raster_command(r, c, arg & 0xFFFFFFu); }

static void target(raster *r)
{
    cmd(r, 0x9C, FB & 0xFFFFFF);
    cmd(r, 0x9D, 512);
    cmd(r, 0xD2, 3);                     /* RGBA8 */
    cmd(r, 0xD4, 0);
    cmd(r, 0xD5, 479 | 271u << 10);      /* scissor: the whole screen */
}

static uint32_t *fb(void) { return (uint32_t *)psp_ptr(p, FB, 512 * 272 * 4); }

static uint32_t pixel(int x, int y)
{
    uint32_t v;
    memcpy(&v, (uint8_t *)fb() + ((size_t)y * 512 + (size_t)x) * 4, 4);
    return v;
}

/* The colour alone: the target's alpha is its stencil, kept by draws with the stencil test off. */
static uint32_t rgb(int x, int y) { return pixel(x, y) & 0xFFFFFFu; }

static void put16(uint8_t *b, int v) { b[0] = (uint8_t)v; b[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *b, uint32_t v) { memcpy(b, &v, 4); }
static void putf(uint8_t *b, float f) { memcpy(b, &f, 4); }

/* A through-mode sprite (colour 8888, 16-bit positions: 12 bytes a vertex). */
static void sprite(raster *r, int x0, int y0, int x1, int y1, uint32_t abgr)
{
    uint8_t *v = psp_ptr(p, VERTS, 24);
    memset(v, 0, 24);
    put32(v, abgr); put16(v + 4, x0); put16(v + 6, y0);
    put32(v + 12, abgr); put16(v + 16, x1); put16(v + 18, y1);
    cmd(r, 0x12, 7u << 2 | 2u << 7 | 1u << 23);
    r->vaddr = VERTS;
    cmd(r, 0x04, 6u << 16 | 2);
}

static void test_stencil(void)
{
    raster r;
    raster_init(&r, p);
    target(&r);
    /* the left half holds stencil 0xF4, the right half 0 */
    for (int y = 0; y < 272; y++)
        for (int x = 0; x < 480; x++) fb()[y * 512 + x] = x < 240 ? 0xF4102030u : 0x00102030u;
    cmd(&r, 0x24, 1);                                 /* stencil test on */
    cmd(&r, 0xDC, 2 | 0xF4u << 8 | 0xFFu << 16);      /* EQUAL 0xF4, mask 0xFF */
    cmd(&r, 0xDD, 4 | 0u << 8 | 2u << 16);            /* fail INCR, depth fail KEEP, pass REPLACE */
    sprite(&r, 0, 0, 480, 272, 0x800000FFu);          /* red, alpha 0x80 */
    raster_lists_done(&r);
    CHECK(pixel(100, 100) == 0xF40000FFu);            /* passed: drawn, the stencil replaced by the reference */
    CHECK(pixel(300, 100) == 0x01102030u);            /* failed: colour kept, the stencil incremented */
    sprite(&r, 0, 0, 480, 272, 0x800000FFu);
    raster_lists_done(&r);
    CHECK(pixel(300, 100) == 0x02102030u);
    /* without the test the target's alpha (its stencil, 0xF4 here) is kept: the colour alone is written */
    cmd(&r, 0x24, 0);
    sprite(&r, 0, 0, 10, 10, 0x8000FF00u);
    raster_lists_done(&r);
    CHECK(pixel(5, 5) == 0xF400FF00u);
    /* a 5551 target has a 1-bit stencil: INVERT flips it */
    cmd(&r, 0xD2, 1);
    memset(fb(), 0, 512 * 4);
    cmd(&r, 0x24, 1);
    cmd(&r, 0xDC, 1 | 0u << 8 | 0xFFu << 16);         /* ALWAYS */
    cmd(&r, 0xDD, 0 | 0u << 8 | 3u << 16);            /* pass INVERT */
    sprite(&r, 0, 0, 4, 1, 0x000000FFu);
    raster_lists_done(&r);
    CHECK((((uint16_t *)fb())[0] & 0x801F) == 0x801F);   /* red, and the stencil bit set */
    raster_free(&r);
}

static void identity(raster *r, uint32_t start, uint32_t data, int n)
{
    cmd(r, start, 0);
    for (int i = 0; i < n; i++) {
        int row = n == 16 ? i / 4 : i / 3, col = n == 16 ? i % 4 : i % 3;
        cmd(r, data, fl(row == col ? 1.0f : 0.0f));
    }
}

/* A lit triangle over the screen's centre, its normal facing +z, light 0 from +z. */
static uint32_t lit(raster *r, bool reverse, uint32_t light_type)
{
    uint8_t *v = psp_ptr(p, VERTS, 72);
    static const float pos[3][2] = {{-0.5f, -0.5f}, {0.5f, -0.5f}, {0.0f, 0.5f}};
    for (int i = 0; i < 3; i++) {
        putf(v + 24 * i, 0); putf(v + 24 * i + 4, 0); putf(v + 24 * i + 8, 1);   /* normal */
        putf(v + 24 * i + 12, pos[i][0]); putf(v + 24 * i + 16, pos[i][1]); putf(v + 24 * i + 20, 0);
    }
    memset(fb(), 0, 512 * 272 * 4);
    cmd(r, 0x51, reverse);
    cmd(r, 0x5F, light_type);
    cmd(r, 0x12, 3u << 5 | 3u << 7);    /* float normals and positions */
    r->vaddr = VERTS;
    cmd(r, 0x04, 3u << 16 | 3);
    raster_lists_done(r);
    return pixel(240, 136);
}

static void test_lighting(void)
{
    raster r;
    raster_init(&r, p);
    target(&r);
    identity(&r, 0x3A, 0x3B, 12);
    identity(&r, 0x3C, 0x3D, 12);
    identity(&r, 0x3E, 0x3F, 16);
    cmd(&r, 0x42, fl(240)); cmd(&r, 0x43, fl(-136)); cmd(&r, 0x44, fl(0));
    cmd(&r, 0x45, fl(240)); cmd(&r, 0x46, fl(136)); cmd(&r, 0x47, fl(0));
    cmd(&r, 0x4C, 0); cmd(&r, 0x4D, 0);
    cmd(&r, 0x50, 1);
    cmd(&r, 0x17, 1);                                  /* lighting */
    cmd(&r, 0x18, 1);                                  /* light 0 */
    cmd(&r, 0x63, fl(0)); cmd(&r, 0x64, fl(0)); cmd(&r, 0x65, fl(1));
    cmd(&r, 0x8F, 0); cmd(&r, 0x90, 0x808080); cmd(&r, 0x91, 0x404040);
    cmd(&r, 0x5C, 0x202020); cmd(&r, 0x5D, 0xFF);      /* global ambient */
    cmd(&r, 0x53, 0);                                  /* no colour from the vertex */
    cmd(&r, 0x54, 0);
    cmd(&r, 0x55, 0xFFFFFF); cmd(&r, 0x58, 0xFF);      /* material ambient */
    cmd(&r, 0x56, 0xFFFFFF);                           /* material diffuse */
    cmd(&r, 0x57, 0xFFFFFF);                           /* material specular */
    cmd(&r, 0x5B, fl(0));                              /* specular power 0: N.H^0 = 1 */
    CHECK((lit(&r, false, 0u << 8 | 0) & 0xFFFFFFu) == 0xA0A0A0u);   /* directional, ambient and diffuse: 0x20 + 0x80 */
    CHECK((lit(&r, true, 0u << 8 | 0) & 0xFFFFFFu) == 0x202020u);    /* the normal reversed: ambient alone */
    CHECK((lit(&r, false, 0u << 8 | 1) & 0xFFFFFFu) == 0xE0E0E0u);   /* diffuse and specular: + 0x40 */
    /* the light's own ambient colour counts only for kind 0 (ambient and diffuse) */
    cmd(&r, 0x8F, 0x404040);
    CHECK((lit(&r, false, 0u << 8 | 0) & 0xFFFFFFu) == 0xE0E0E0u);   /* 0x20 + 0x40 + 0x80 */
    CHECK((lit(&r, false, 0u << 8 | 1) & 0xFFFFFFu) == 0xE0E0E0u);   /* diffuse and specular: no ambient, + 0x40 specular */
    cmd(&r, 0x8F, 0);
    cmd(&r, 0x58, 0x80);
    cmd(&r, 0x21, 1);                                  /* blending: alpha, 1 - alpha, over black */
    cmd(&r, 0xDF, 2 | 3u << 4);
    {
        uint32_t red = lit(&r, false, 0u << 8 | 0) & 0xFF;   /* the material's alpha 0x80: about half of 0xA0 */
        CHECK(red > 0x48 && red < 0x58);
    }
    cmd(&r, 0x21, 0);
    cmd(&r, 0x58, 0xFF);
    /* separate specular (LIGHT_MODE 1) on a textured triangle: the lit colour 0xA0 modulated by a
       grey 0x80 texture (0x50), then the specular 0x40 added after it (0x90); added before the
       texture it would give (0xE0 x 0x80) / 255 = 0x70 */
    {
        uint8_t *v = psp_ptr(p, VERTS, 96);
        uint8_t *tex = psp_ptr(p, TEX, 4 * 4 * 4);
        static const float pos[3][2] = {{-0.5f, -0.5f}, {0.5f, -0.5f}, {0.0f, 0.5f}};
        for (int i = 0; i < 16; i++) put32(tex + 4 * i, 0xFF808080u);
        for (int i = 0; i < 3; i++) {
            uint8_t *e = v + 32 * i;
            putf(e, 0.5f); putf(e + 4, 0.5f);                                 /* texture coordinates */
            putf(e + 8, 0); putf(e + 12, 0); putf(e + 16, 1);                 /* normal */
            putf(e + 20, pos[i][0]); putf(e + 24, pos[i][1]); putf(e + 28, 0);
        }
        memset(fb(), 0, 512 * 272 * 4);
        cmd(&r, 0x51, 0);
        cmd(&r, 0x5F, 0u << 8 | 1);                     /* directional, diffuse and specular */
        cmd(&r, 0x5E, 1);                               /* separate specular */
        cmd(&r, 0x1E, 1);                               /* texture on: 4x4 RGBA8, modulate */
        cmd(&r, 0xA0, TEX & 0xFFFFFF); cmd(&r, 0xA8, 4 | (TEX >> 24) << 16);
        cmd(&r, 0xB8, 2 | 2u << 8); cmd(&r, 0xC3, 3); cmd(&r, 0xC2, 0); cmd(&r, 0xC9, 0);
        cmd(&r, 0x12, 3u | 3u << 5 | 3u << 7);         /* float texture coordinates, normals, positions */
        r.vaddr = VERTS;
        cmd(&r, 0x04, 3u << 16 | 3);
        raster_lists_done(&r);
        CHECK((pixel(240, 136) & 0xFFFFFF) == 0x909090u);
        cmd(&r, 0x1E, 0);
        cmd(&r, 0x5E, 0);
    }
    raster_free(&r);
}

/* Overlapping translucent triangles all over the screen: one thread and four give the same. */
/* Identity world, view and projection; the viewport maps -1..1 onto the screen (y up). */
static void space(raster *r)
{
    identity(r, 0x3A, 0x3B, 12);
    identity(r, 0x3C, 0x3D, 12);
    identity(r, 0x3E, 0x3F, 16);
    cmd(r, 0x42, fl(240)); cmd(r, 0x43, fl(-136)); cmd(r, 0x44, fl(0));
    cmd(r, 0x45, fl(240)); cmd(r, 0x46, fl(136)); cmd(r, 0x47, fl(0));
    cmd(r, 0x4C, 0); cmd(r, 0x4D, 0);
    cmd(r, 0x50, 1);
}

static uint32_t count_drawn(void)
{
    uint32_t n = 0;
    for (int y = 0; y < 272; y++)
        for (int x = 0; x < 480; x++) n += pixel(x, y) != 0;
    return n;
}

/* sceGuColorFunc: (rgb & mask) against (ref & mask); sceGuLogicalOp on the framebuffer's value. */
static void test_color_test_and_logic(void)
{
    raster r;
    raster_init(&r, p);
    target(&r);
    for (int i = 0; i < 512 * 272; i++) fb()[i] = 0x00102030u;
    cmd(&r, 0x27, 1);
    cmd(&r, 0xD8, 2);                                  /* EQUAL */
    cmd(&r, 0xD9, 0x0000FF);                           /* red */
    cmd(&r, 0xDA, 0xFFFFFF);
    sprite(&r, 0, 0, 10, 10, 0xFF0000FFu);
    sprite(&r, 10, 0, 20, 10, 0xFF00FF00u);
    raster_lists_done(&r);
    CHECK(rgb(5, 5) == 0x0000FFu);                 /* red: passes */
    CHECK(pixel(15, 5) == 0x00102030u);                /* green: fails, kept */
    cmd(&r, 0xD8, 3);                                  /* NOTEQUAL */
    sprite(&r, 20, 0, 30, 10, 0xFF0000FFu);
    sprite(&r, 30, 0, 40, 10, 0xFF00FF00u);
    raster_lists_done(&r);
    CHECK(pixel(25, 5) == 0x00102030u);
    CHECK(rgb(35, 5) == 0x00FF00u);
    cmd(&r, 0xD8, 2);
    cmd(&r, 0xD9, 0x0000F0); cmd(&r, 0xDA, 0x0000F0);  /* only the red's top four bits count */
    sprite(&r, 40, 0, 50, 10, 0xFF00FFF8u);
    raster_lists_done(&r);
    CHECK(rgb(45, 5) == 0x00FFF8u);
    cmd(&r, 0xD8, 0);                                  /* NEVER */
    sprite(&r, 50, 0, 60, 10, 0xFF0000FFu);
    raster_lists_done(&r);
    CHECK(pixel(55, 5) == 0x00102030u);
    cmd(&r, 0x27, 0);

    cmd(&r, 0x28, 1);
    cmd(&r, 0xE6, 6);                                  /* XOR */
    sprite(&r, 0, 20, 10, 30, 0xFF0000FFu);
    cmd(&r, 0xE6, 0);                                  /* CLEAR */
    sprite(&r, 10, 20, 20, 30, 0xFF0000FFu);
    cmd(&r, 0xE6, 10);                                 /* INVERTED: not the framebuffer */
    sprite(&r, 20, 20, 30, 30, 0xFF0000FFu);
    cmd(&r, 0xE6, 12);                                 /* COPY_INVERTED: not the fragment */
    sprite(&r, 30, 20, 40, 30, 0xFF0000FFu);
    cmd(&r, 0xE6, 2);                                  /* AND_REVERSE: fragment and not framebuffer */
    sprite(&r, 40, 20, 50, 30, 0xFF0000FFu);
    raster_lists_done(&r);
    CHECK(rgb(5, 25) == 0x1020CFu);
    CHECK(pixel(15, 25) == 0);
    CHECK(rgb(25, 25) == 0xEFDFCFu);
    CHECK(pixel(35, 25) == 0x00FFFF00u);
    CHECK(rgb(45, 25) == 0x0000CFu);
    cmd(&r, 0x28, 0);
    raster_free(&r);
}

/* A triangle over the centre with colour 8888 and float positions (16 bytes a vertex) at z. */
static void put_tri(uint8_t *v, int stride, int at, float dx, float z, uint32_t abgr)
{
    static const float pos[3][2] = {{-0.5f, -0.5f}, {0.5f, -0.5f}, {0.0f, 0.5f}};
    for (int i = 0; i < 3; i++) {
        uint8_t *e = v + stride * i + at;
        put32(e, abgr);
        putf(e + 4, pos[i][0] + dx); putf(e + 8, pos[i][1]); putf(e + 12, z);
    }
}

/* sceGuFog(near, far, colour): the vertex's colour share (far + z) / (far - near) in view space. */
static void test_fog(void)
{
    raster r;
    uint8_t *v = psp_ptr(p, VERTS, 48);
    raster_init(&r, p);
    target(&r);
    space(&r);
    put_tri(v, 16, 0, 0, 0, 0xFFFFFFFFu);
    cmd(&r, 0x1F, 1);
    cmd(&r, 0xCD, fl(1.0f));                           /* far 1 */
    cmd(&r, 0xCE, fl(0.5f));                           /* 1 / (far - near), near -1: z 0 is halfway */
    cmd(&r, 0xCF, 0x0000FF);                           /* red fog */
    cmd(&r, 0x12, 7u << 2 | 3u << 7);
    memset(fb(), 0, 512 * 272 * 4);
    r.vaddr = VERTS;
    cmd(&r, 0x04, 3u << 16 | 3);
    raster_lists_done(&r);
    CHECK(rgb(240, 136) == 0x8080FFu);             /* half white, half red; alpha untouched */
    cmd(&r, 0xCD, fl(4.0f));                           /* well before the fog: none */
    memset(fb(), 0, 512 * 272 * 4);
    r.vaddr = VERTS;
    cmd(&r, 0x04, 3u << 16 | 3);
    raster_lists_done(&r);
    CHECK(rgb(240, 136) == 0xFFFFFFu);
    cmd(&r, 0xCD, fl(-1.0f));                          /* beyond far: all fog */
    memset(fb(), 0, 512 * 272 * 4);
    r.vaddr = VERTS;
    cmd(&r, 0x04, 3u << 16 | 3);
    raster_lists_done(&r);
    CHECK(rgb(240, 136) == 0x0000FFu);
    cmd(&r, 0x1F, 0);
    raster_free(&r);
}

/* Morphing: two copies of each vertex weighted by MORPH_WEIGHT 0x2C/0x2D. Skinning: positions
   through BONE_MATRIX 0x2A/0x2B, weighted. */
static void test_morph_and_skinning(void)
{
    raster r;
    uint8_t *v = psp_ptr(p, VERTS, 96);
    raster_init(&r, p);
    target(&r);
    space(&r);
    /* copy 0 red at the centre, copy 1 blue moved off the screen's centre */
    put_tri(v, 32, 0, 0, 0, 0xFF0000FFu);
    put_tri(v, 32, 16, 3, 0, 0xFFFF0000u);
    cmd(&r, 0x12, 7u << 2 | 3u << 7 | 1u << 18);
    cmd(&r, 0x2C, fl(1)); cmd(&r, 0x2D, fl(0));
    memset(fb(), 0, 512 * 272 * 4);
    r.vaddr = VERTS;
    cmd(&r, 0x04, 3u << 16 | 3);
    raster_lists_done(&r);
    CHECK(rgb(240, 136) == 0x0000FFu);
    cmd(&r, 0x2C, fl(0)); cmd(&r, 0x2D, fl(1));
    memset(fb(), 0, 512 * 272 * 4);
    r.vaddr = VERTS;
    cmd(&r, 0x04, 3u << 16 | 3);
    raster_lists_done(&r);
    CHECK(pixel(240, 136) == 0);                       /* copy 1 alone: away from the centre */
    put_tri(v, 32, 16, 0, 0, 0xFFFF0000u);
    cmd(&r, 0x2C, fl(0.5f)); cmd(&r, 0x2D, fl(0.5f));
    memset(fb(), 0, 512 * 272 * 4);
    r.vaddr = VERTS;
    cmd(&r, 0x04, 3u << 16 | 3);
    raster_lists_done(&r);
    CHECK(rgb(240, 136) == 0x800080u);             /* the colours blended too */

    /* two float weights 0.5 each; bone 0 moves by +4 in x, bone 1 not at all: +2 in all, bringing
       a triangle drawn at x - 2 back over the centre */
    {
        static const float bones[2][12] = {{1, 0, 0, 0, 1, 0, 0, 0, 1, 4, 0, 0}, {1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0}};
        cmd(&r, 0x2A, 0);
        for (int b = 0; b < 2; b++)
            for (int i = 0; i < 12; i++) cmd(&r, 0x2B, fl(bones[b][i]));
        for (int i = 0; i < 3; i++) { putf(v + 24 * i, 0.5f); putf(v + 24 * i + 4, 0.5f); }
        put_tri(v, 24, 8, -2, 0, 0xFF00FF00u);
        cmd(&r, 0x12, 3u << 9 | 1u << 14 | 7u << 2 | 3u << 7);
        memset(fb(), 0, 512 * 272 * 4);
        r.vaddr = VERTS;
        cmd(&r, 0x04, 3u << 16 | 3);
        raster_lists_done(&r);
        CHECK(rgb(240, 136) == 0x00FF00u);
        CHECK(pixel(30, 136) == 0);                    /* not where the vertices alone put it */
    }
    raster_free(&r);
}

/* sceGuTexMapMode(GU_TEXTURE_MATRIX) with GU_UV: the texture matrix on (u, v, 0), divided by its
   third component. A 4x4 texture, red on the left half and green on the right. */
static void test_tex_projection(void)
{
    raster r;
    uint8_t *v = psp_ptr(p, VERTS, 72);
    uint8_t *tex = psp_ptr(p, TEX, 64);
    static const float pos[3][2] = {{-0.5f, -0.5f}, {0.5f, -0.5f}, {0.0f, 0.5f}};
    static const float tm[12] = {1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 2};
    raster_init(&r, p);
    target(&r);
    space(&r);
    for (int i = 0; i < 16; i++) put32(tex + 4 * i, (i & 3) < 2 ? 0xFF0000FFu : 0xFF00FF00u);
    for (int i = 0; i < 3; i++) {
        putf(v + 20 * i, 0.75f); putf(v + 20 * i + 4, 0.5f);
        putf(v + 20 * i + 8, pos[i][0]); putf(v + 20 * i + 12, pos[i][1]); putf(v + 20 * i + 16, 0);
    }
    cmd(&r, 0x1E, 1);
    cmd(&r, 0xA0, TEX & 0xFFFFFF); cmd(&r, 0xA8, 4 | (TEX >> 24) << 16);
    cmd(&r, 0xB8, 2 | 2u << 8); cmd(&r, 0xC3, 3); cmd(&r, 0xC2, 0); cmd(&r, 0xC9, 3 | 1u << 8);   /* replace, RGBA */
    cmd(&r, 0x48, fl(1)); cmd(&r, 0x49, fl(1)); cmd(&r, 0x4A, fl(0)); cmd(&r, 0x4B, fl(0));
    cmd(&r, 0x12, 3u | 3u << 7);
    memset(fb(), 0, 512 * 272 * 4);
    r.vaddr = VERTS;
    cmd(&r, 0x04, 3u << 16 | 3);
    raster_lists_done(&r);
    CHECK(rgb(240, 136) == 0x00FF00u);             /* u 0.75: green */
    cmd(&r, 0x40, 0);
    for (int i = 0; i < 12; i++) cmd(&r, 0x41, fl(tm[i]));
    cmd(&r, 0xC0, 1 | 1u << 8);                        /* projection, from the texture coordinates */
    memset(fb(), 0, 512 * 272 * 4);
    r.vaddr = VERTS;
    cmd(&r, 0x04, 3u << 16 | 3);
    raster_lists_done(&r);
    CHECK(rgb(240, 136) == 0x0000FFu);             /* u 0.75 / 2: red */
    cmd(&r, 0xC0, 0);
    cmd(&r, 0x1E, 0);
    raster_free(&r);
}

/* A flat 4x4 Bezier patch over the screen's centre, drawn as triangles, lines (PATCH_PRIMITIVE
   1) and points (2): filled, a grid, and the samples alone. */
static void test_patch_prims(void)
{
    raster r;
    uint32_t n[3];
    uint8_t *v = psp_ptr(p, VERTS, 16 * 16);
    raster_init(&r, p);
    target(&r);
    space(&r);
    for (int j = 0; j < 4; j++)
        for (int i = 0; i < 4; i++) {
            uint8_t *e = v + 16 * (j * 4 + i);
            put32(e, 0xFFFFFFFFu);
            putf(e + 4, -0.5f + (float)i / 3.0f); putf(e + 8, -0.5f + (float)j / 3.0f); putf(e + 12, 0);
        }
    cmd(&r, 0x12, 7u << 2 | 3u << 7);
    cmd(&r, 0x36, 4 | 4u << 8);                        /* 4 divisions each way: 5x5 samples */
    for (int k = 0; k < 3; k++) {
        cmd(&r, 0x37, (uint32_t)k);
        memset(fb(), 0, 512 * 272 * 4);
        r.vaddr = VERTS;
        cmd(&r, 0x05, 4 | 4u << 8);
        raster_lists_done(&r);
        n[k] = count_drawn();
    }
    CHECK(n[0] > 30000);                               /* 240 x 136, filled */
    CHECK(n[1] > 1000 && n[1] < 5000);                 /* 10 lines of about 240 or 136 pixels */
    CHECK(n[2] >= 16 && n[2] <= 25);                   /* the 25 samples (some may share a pixel) */
    raster_free(&r);
}

static void test_threads(void)
{
    static uint32_t one[512 * 272];
    const int n = 400;
    uint8_t *v = psp_ptr(p, VERTS, (uint32_t)n * 3 * 12);
    uint32_t seed = 12345;
    for (int i = 0; i < n * 3; i++) {
        seed = seed * 1103515245u + 12345u;
        put32(v + 12 * i, (seed >> 8) | 0x40000000u);
        seed = seed * 1103515245u + 12345u;
        put16(v + 12 * i + 4, (int)(seed >> 16) % 520 - 20);
        seed = seed * 1103515245u + 12345u;
        put16(v + 12 * i + 6, (int)(seed >> 16) % 300 - 14);
        put16(v + 12 * i + 8, 0);
    }
    for (int t = 0; t < 2; t++) {
        raster r;
        raster_init(&r, p);
        r.threads = t == 0 ? 1 : 4;
        target(&r);
        cmd(&r, 0x50, 1);
        cmd(&r, 0x21, 1);                              /* blending: alpha, 1 - alpha */
        cmd(&r, 0xDF, 2 | 3u << 4);
        memset(fb(), 0, 512 * 272 * 4);
        cmd(&r, 0x12, 7u << 2 | 2u << 7 | 1u << 23);
        r.vaddr = VERTS;
        cmd(&r, 0x04, 3u << 16 | (uint32_t)(n * 3));
        raster_lists_done(&r);
        if (t == 0) memcpy(one, fb(), sizeof one);
        else CHECK(memcmp(one, fb(), sizeof one) == 0);
        CHECK(r.pixels > 100000);
        raster_free(&r);
    }
}

/* A grid of quads, two triangles each, whose shared edges lie on pixel centres (x + 0.5, y + 0.5), as
   the world map's tiles do while Cecil walks: each pixel is drawn once, neither left black nor drawn
   twice (the blend adds), whichever corner the triangles start from. */
static void test_shared_edges(void)
{
    static const float ys[6] = {10.25f, 36.5f, 61.5f, 93.25f, 120.5f, 150.75f};
    for (int first = 0; first < 3; first++) {
        for (int cols = 3; cols <= 17; cols += 7) {
            raster r;
            uint32_t holes = 0, twice = 0;
            float w = (float)(int)(400.0f / (float)cols) + 0.25f;
            raster_init(&r, p);
            memset(fb(), 0, 512 * 272 * 4);
            target(&r);
            cmd(&r, 0x21, 1);
            cmd(&r, 0xDF, 10u | 10u << 4);   /* source x fixed + destination x fixed */
            cmd(&r, 0xE0, 0xFFFFFF);
            cmd(&r, 0xE1, 0xFFFFFF);
            cmd(&r, 0x12, 7u << 2 | 3u << 7 | 1u << 23);   /* colour 8888, float positions, 2D */
            for (int j = 0; j < 5; j++) {
                for (int i = 0; i < cols; i++) {
                    float x0 = 20.5f + w * (float)i, x1 = 20.5f + w * (float)(i + 1);
                    const float q[6][2] = {{x0, ys[j]}, {x1, ys[j]}, {x0, ys[j + 1]},
                                           {x1, ys[j]}, {x1, ys[j + 1]}, {x0, ys[j + 1]}};
                    uint8_t *v = psp_ptr(p, VERTS, 6 * 16);
                    for (int k = 0; k < 6; k++) {
                        const float *c = q[k / 3 * 3 + (k + first) % 3];
                        put32(v + 16 * k, 0x404040);
                        putf(v + 16 * k + 4, c[0]); putf(v + 16 * k + 8, c[1]); putf(v + 16 * k + 12, 0);
                    }
                    r.vaddr = VERTS;
                    cmd(&r, 0x04, 3u << 16 | 6);
                    raster_flush(&r);
                }
            }
            for (int y = 11; y < 150; y++)
                for (int x = 21; x < 20 + (int)(w * (float)cols); x++) {
                    holes += rgb(x, y) == 0;
                    twice += rgb(x, y) > 0x404040;
                }
            CHECK(holes == 0);
            CHECK(twice == 0);
            raster_free(&r);
        }
    }
}

int main(void)
{
    p = psp_create();
    if (!p) return 1;
    test_stencil();
    test_lighting();
    test_color_test_and_logic();
    test_fog();
    test_morph_and_skinning();
    test_tex_projection();
    test_patch_prims();
    test_threads();
    test_shared_edges();
    psp_destroy(p);
    TEST_DONE();
}
