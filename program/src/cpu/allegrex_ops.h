/* Allegrex instruction semantics as static inline functions, shared by the interpreter and (from
   phase 4) the generated C (recomp/codegen.c), so the two can't disagree. Only fixed-width C, no library calls but
   memcpy and float maths. Every operation that can fail sets c->stop and returns a harmless value;
   the caller checks c->stop after the instruction. */
#ifndef RW_CPU_ALLEGREX_OPS_H
#define RW_CPU_ALLEGREX_OPS_H

#ifdef RW_GENERATED
/* generated code: no C library; the module defines these through the runtime (recomp/rw_rt.h),
   calling the program's own C library so the results are the interpreter's */
#include "allegrex.h"
double rw_m_nearbyint(double x);
double rw_m_trunc(double x);
double rw_m_ceil(double x);
double rw_m_floor(double x);
#define nearbyint rw_m_nearbyint
#define trunc rw_m_trunc
#define ceil rw_m_ceil
#define floor rw_m_floor
#else
#include "cpu/allegrex.h"

#include <math.h>
#include <string.h>
#endif

/* ---- memory: 64 KiB pages, addresses modulo 512 MiB (0x4xxxxxxx uncached and 0x8xxxxxxx kernel
   views mirror the same memory) ---- */
static inline uint8_t *alg_host(alg_cpu *c, uint32_t a, uint32_t n)
{
    uint32_t m = a & 0x1FFFFFFFu;
    uint8_t *p = c->page[m >> ALG_PAGE_BITS];
    if (!p || ((m & 0xFFFFu) + n) > 0x10000u) {   /* unmapped, or straddling a page */
        if (!c->stop) { c->stop = ALG_STOP_FAULT; c->stop_arg = a; }
        return NULL;
    }
    return p + (m & 0xFFFFu);
}

/* A load's or store's fast path as an expression: the host bytes of an access of n (1, 2 or 4) bytes
   at a when a is aligned to n and its page is mapped (it can't straddle a page then), else NULL and
   alg_rd / alg_wr take the access, faulting as they do. The generated code uses it in place because
   TinyCC inlines nothing (a call per load, three deep, was most of its time). */
#define ALG_PAGE_OF(c, a) ((c)->page[((a) & 0x1FFFFFFFu) >> ALG_PAGE_BITS])
/* The generated code's form (codegen 5): the page once (NULL: not mapped), then the offset in it. */
#define ALG_PG(c, a) ALG_PAGE_OF(c, a)
#define ALG_OFF(a) ((a) & ((1u << ALG_PAGE_BITS) - 1u))
#define ALG_FAST(c, a, n) (((a) & ((n) - 1u)) || !ALG_PAGE_OF(c, a) ? (uint8_t *)0 :                            ALG_PAGE_OF(c, a) + ((a) & ((1u << ALG_PAGE_BITS) - 1u)))
/* Loads and stores at host bytes p from ALG_FAST (aligned), in one host access each: the generated
   code runs on little-endian hosts only (x86-64, ARM64), where these are the guest's byte order. */
#define ALG_LD8(p) ((uint32_t)*(const uint8_t *)(p))
#define ALG_LD16(p) ((uint32_t)*(const uint16_t *)(const void *)(p))
#define ALG_LD32(p) (*(const uint32_t *)(const void *)(p))
#define ALG_ST8(p, v) (*(uint8_t *)(p) = (uint8_t)(v))
#define ALG_ST16(p, v) (*(uint16_t *)(void *)(p) = (uint16_t)(v))
#define ALG_ST32(p, v) (*(uint32_t *)(void *)(p) = (uint32_t)(v))

static inline bool alg_aligned(alg_cpu *c, uint32_t a, uint32_t n)
{
    if (a & (n - 1)) {
        if (!c->stop) { c->stop = ALG_STOP_UNALIGNED; c->stop_arg = a; }
        return false;
    }
    return true;
}

static inline uint32_t alg_rd8(alg_cpu *c, uint32_t a)
{
    uint8_t *p = alg_host(c, a, 1);
    return p ? *p : 0;
}

static inline uint32_t alg_rd16(alg_cpu *c, uint32_t a)
{
    uint8_t *p = alg_aligned(c, a, 2) ? alg_host(c, a, 2) : NULL;
    return p ? (uint32_t)p[0] | (uint32_t)p[1] << 8 : 0;
}

static inline uint32_t alg_rd32(alg_cpu *c, uint32_t a)
{
    uint8_t *p = alg_aligned(c, a, 4) ? alg_host(c, a, 4) : NULL;
    return p ? (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24 : 0;
}

static inline void alg_wr8(alg_cpu *c, uint32_t a, uint32_t v)
{
    uint8_t *p = alg_host(c, a, 1);
    if (p) *p = (uint8_t)v;
}

static inline void alg_wr16(alg_cpu *c, uint32_t a, uint32_t v)
{
    uint8_t *p = alg_aligned(c, a, 2) ? alg_host(c, a, 2) : NULL;
    if (p) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
}

static inline void alg_wr32(alg_cpu *c, uint32_t a, uint32_t v)
{
    uint8_t *p = alg_aligned(c, a, 4) ? alg_host(c, a, 4) : NULL;
    if (p) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
}

/* Unaligned word access, little-endian (MIPS32 manual, LWL/LWR/SWL/SWR): b = address & 3 picks
   which bytes of the aligned word meet which bytes of the register. */
static inline uint32_t alg_lwl(alg_cpu *c, uint32_t a, uint32_t rt)
{
    uint32_t b = a & 3, w = alg_rd32(c, a & ~3u);
    return (rt & (0x00FFFFFFu >> (b * 8))) | (w << ((3 - b) * 8));
}

static inline uint32_t alg_lwr(alg_cpu *c, uint32_t a, uint32_t rt)
{
    uint32_t b = a & 3, w = alg_rd32(c, a & ~3u);
    return (rt & (b ? 0xFFFFFF00u << ((3 - b) * 8) : 0)) | (w >> (b * 8));
}

static inline void alg_swl(alg_cpu *c, uint32_t a, uint32_t rt)
{
    uint32_t b = a & 3, w = alg_rd32(c, a & ~3u);
    w = (w & (b == 3 ? 0 : 0xFFFFFF00u << (b * 8))) | (rt >> ((3 - b) * 8));
    alg_wr32(c, a & ~3u, w);
}

static inline void alg_swr(alg_cpu *c, uint32_t a, uint32_t rt)
{
    uint32_t b = a & 3, w = alg_rd32(c, a & ~3u);
    w = (w & (0x00FFFFFFu >> ((3 - b) * 8))) | (rt << (b * 8));
    alg_wr32(c, a & ~3u, w);
}

/* ---- integer ---- */
static inline uint32_t alg_add_trap(alg_cpu *c, uint32_t a, uint32_t b)
{
    uint32_t r = a + b;
    if (((a ^ r) & (b ^ r)) >> 31) { if (!c->stop) c->stop = ALG_STOP_OVERFLOW; return a; }
    return r;
}

static inline uint32_t alg_sub_trap(alg_cpu *c, uint32_t a, uint32_t b)
{
    uint32_t r = a - b;
    if (((a ^ b) & (a ^ r)) >> 31) { if (!c->stop) c->stop = ALG_STOP_OVERFLOW; return a; }
    return r;
}

/* The simple operations as expressions too, for the generated code (TinyCC inlines nothing: a call
   each); the functions use the same ones. _K: a shift of 1 to 31 known when the code is generated
   (0 is a move); a, s and m are read more than once, so plain values only. */
#define ALG_SLT(a, b) ((uint32_t)((int32_t)(a) < (int32_t)(b)))
#define ALG_SEB(a) ((uint32_t)(int32_t)(int8_t)(uint8_t)(a))
#define ALG_SEH(a) ((uint32_t)(int32_t)(int16_t)(uint16_t)(a))
#define ALG_ROTR_K(a, s) ((a) >> (s) | (a) << (32u - (s)))
#define ALG_SRA_K(a, s) ((a) >> (s) | (0u - ((a) >> 31)) << (32u - (s)))
#define ALG_MAX(a, b) ((int32_t)(a) > (int32_t)(b) ? (a) : (b))
#define ALG_MIN(a, b) ((int32_t)(a) < (int32_t)(b) ? (a) : (b))
/* ext and ins with their mask m: (1 << size) - 1, all ones for 32 bits */
#define ALG_EXT_M(rs, pos, m) ((rs) >> (pos) & (m))
#define ALG_INS_M(rt, rs, pos, m) (((rt) & ~((m) << (pos))) | (((rs) << (pos)) & ((m) << (pos))))
#define ALG_FIELD_MASK(size) ((size) >= 32 ? ~0u : (1u << (size)) - 1u)
/* mult and multu as statements (hi:lo from the 64-bit product) */
#define ALG_MULT(c, a, b) do { int64_t p_ = (int64_t)(int32_t)(a) * (int32_t)(b); (c)->lo = (uint32_t)p_; (c)->hi = (uint32_t)((uint64_t)p_ >> 32); } while (0)
#define ALG_MULTU(c, a, b) do { uint64_t p_ = (uint64_t)(a) * (b); (c)->lo = (uint32_t)p_; (c)->hi = (uint32_t)(p_ >> 32); } while (0)
static inline uint32_t alg_slt(uint32_t a, uint32_t b) { return ALG_SLT(a, b); }
static inline uint32_t alg_sltu(uint32_t a, uint32_t b) { return a < b; }
static inline uint32_t alg_sra(uint32_t a, uint32_t s) { s &= 31; return s ? ALG_SRA_K(a, s) : a; }
static inline uint32_t alg_rotr(uint32_t a, uint32_t s) { s &= 31; return s ? ALG_ROTR_K(a, s) : a; }
static inline uint32_t alg_max(uint32_t a, uint32_t b) { return ALG_MAX(a, b); }
static inline uint32_t alg_min(uint32_t a, uint32_t b) { return ALG_MIN(a, b); }

static inline uint32_t alg_clz(uint32_t a)
{
    uint32_t n = 0;
    if (!a) return 32;
    while (!(a & 0x80000000u)) { a <<= 1; n++; }
    return n;
}

static inline uint32_t alg_seb(uint32_t a) { return ALG_SEB(a); }
static inline uint32_t alg_seh(uint32_t a) { return ALG_SEH(a); }
static inline uint32_t alg_wsbh(uint32_t a) { return (a & 0xFF00FF00u) >> 8 | (a & 0x00FF00FFu) << 8; }
static inline uint32_t alg_wsbw(uint32_t a) { return a >> 24 | (a >> 8 & 0xFF00u) | (a << 8 & 0xFF0000u) | a << 24; }

static inline uint32_t alg_bitrev(uint32_t a)
{
    uint32_t r = 0;
    for (int i = 0; i < 32; i++) { r = r << 1 | (a & 1); a >>= 1; }
    return r;
}

static inline uint32_t alg_ext(uint32_t rs, uint32_t pos, uint32_t size) { return ALG_EXT_M(rs, pos, ALG_FIELD_MASK(size)); }

static inline uint32_t alg_ins(uint32_t rt, uint32_t rs, uint32_t pos, uint32_t size)
{
    uint32_t m = ALG_FIELD_MASK(size);
    return ALG_INS_M(rt, rs, pos, m);
}

static inline void alg_mult(alg_cpu *c, uint32_t a, uint32_t b) { ALG_MULT(c, a, b); }
static inline void alg_multu(alg_cpu *c, uint32_t a, uint32_t b) { ALG_MULTU(c, a, b); }

static inline uint64_t alg_hilo(const alg_cpu *c) { return (uint64_t)c->hi << 32 | c->lo; }
static inline void alg_set_hilo(alg_cpu *c, uint64_t v) { c->lo = (uint32_t)v; c->hi = (uint32_t)(v >> 32); }
static inline void alg_madd(alg_cpu *c, uint32_t a, uint32_t b) { alg_set_hilo(c, alg_hilo(c) + (uint64_t)((int64_t)(int32_t)a * (int32_t)b)); }
static inline void alg_maddu(alg_cpu *c, uint32_t a, uint32_t b) { alg_set_hilo(c, alg_hilo(c) + (uint64_t)a * b); }
static inline void alg_msub(alg_cpu *c, uint32_t a, uint32_t b) { alg_set_hilo(c, alg_hilo(c) - (uint64_t)((int64_t)(int32_t)a * (int32_t)b)); }
static inline void alg_msubu(alg_cpu *c, uint32_t a, uint32_t b) { alg_set_hilo(c, alg_hilo(c) - (uint64_t)a * b); }

/* Division by zero has no architectural result; these are the values a MIPS divider leaves
   (quotient all ones or one by sign, remainder the dividend). To confirm on the game. */
static inline void alg_div(alg_cpu *c, uint32_t a, uint32_t b)
{
    int32_t x = (int32_t)a, y = (int32_t)b;
    if (y == 0) { c->lo = x < 0 ? 1u : 0xFFFFFFFFu; c->hi = a; return; }
    if (x == INT32_MIN && y == -1) { c->lo = a; c->hi = 0; return; }
    c->lo = (uint32_t)(x / y); c->hi = (uint32_t)(x % y);
}

static inline void alg_divu(alg_cpu *c, uint32_t a, uint32_t b)
{
    if (b == 0) { c->lo = 0xFFFFFFFFu; c->hi = a; return; }
    c->lo = a / b; c->hi = a % b;
}

/* ---- FPU (single precision) ---- */
static inline float alg_f(const alg_cpu *c, int r) { return c->fpr.f[r]; }

/* cvt.w.s and friends: out-of-range and NaN give 0x7FFFFFFF (the MIPS "invalid" result). */
static inline uint32_t alg_f2i(float f, int mode)
{
    double d = (double)f, r;
    if (d != d || d >= 2147483648.0 || d < -2147483648.0) return 0x7FFFFFFFu;
    switch (mode) {
    case 0: r = nearbyint(d); break;      /* round to nearest even (the host's default mode) */
    case 1: r = trunc(d); break;
    case 2: r = ceil(d); break;
    default: r = floor(d); break;
    }
    if (r >= 2147483648.0 || r < -2147483648.0) return 0x7FFFFFFFu;
    return (uint32_t)(int32_t)r;
}

/* c.cond.s: cond bit 0 = true if unordered, 1 = if equal, 2 = if less (MIPS32 manual). */
static inline bool alg_fcmp(float a, float b, uint32_t cond)
{
    bool un = a != a || b != b;
    if (un) return (cond & 1) != 0;
    return ((cond & 2) && a == b) || ((cond & 4) && a < b);
}

/* ---- VFPU pieces shared by cpu/vfpu.c and the generated C (see vfpu.c for the conventions) ---- */

/* Element i of an n-lane vector register: v[matrix*16 + column*4 + row], rows when transposed. */
static inline int alg_vidx(int reg, int n, int i)
{
    int m = (reg >> 2) & 7, col = reg & 3, t = (reg >> 5) & 1, start;
    if (n == 1) return m * 16 + col * 4 + ((reg >> 5) & 3);
    start = n == 2 ? ((reg >> 6) & 1) * 2 : n == 3 ? (reg >> 6) & 1 : 0;
    return t ? m * 16 + ((start + i) & 3) * 4 + col : m * 16 + col * 4 + ((start + i) & 3);
}

static inline float alg_fbits(uint32_t u) { union { uint32_t u; float f; } x; x.u = u; return x.f; }
static inline uint32_t alg_ubits(float f) { union { uint32_t u; float f; } x; x.f = f; return x.u; }

static inline float alg_vabs(float x) { return alg_fbits(alg_ubits(x) & 0x7FFFFFFFu); }
static inline float alg_vsat0(float x) { return x != x ? x : x < 0.0f ? 0.0f : x > 1.0f ? 1.0f : x; }    /* vsat0: 0..1 */
static inline float alg_vsat1(float x) { return x != x ? x : x < -1.0f ? -1.0f : x > 1.0f ? 1.0f : x; }  /* vsat1: -1..1 */

/* lv.q: four words at a 16-byte aligned address into lanes l[0..3], written only if all four read. */
static inline void alg_lvq(alg_cpu *c, uint32_t ea, int l0, int l1, int l2, int l3)
{
    float q[4];
    if (ea & 15) { if (!c->stop) { c->stop = ALG_STOP_UNALIGNED; c->stop_arg = ea; } return; }
    for (uint32_t i = 0; i < 4; i++) q[i] = alg_fbits(alg_rd32(c, ea + 4 * i));
    if (c->stop) return;
    c->v[l0] = q[0]; c->v[l1] = q[1]; c->v[l2] = q[2]; c->v[l3] = q[3];
}

/* sv.q: lanes l[0..3] to four words, in order (a fault part way leaves the earlier words written). */
static inline void alg_svq(alg_cpu *c, uint32_t ea, int l0, int l1, int l2, int l3)
{
    float q[4];
    if (ea & 15) { if (!c->stop) { c->stop = ALG_STOP_UNALIGNED; c->stop_arg = ea; } return; }
    q[0] = c->v[l0]; q[1] = c->v[l1]; q[2] = c->v[l2]; q[3] = c->v[l3];
    for (uint32_t i = 0; i < 4; i++) alg_wr32(c, ea + 4 * i, alg_ubits(q[i]));
}

/* lv.s / sv.s: one word, any multiple of 4. */
static inline void alg_lvs(alg_cpu *c, uint32_t ea, int l)
{
    uint32_t w = alg_rd32(c, ea);
    if (!c->stop) c->v[l] = alg_fbits(w);
}
static inline void alg_svs(alg_cpu *c, uint32_t ea, int l) { alg_wr32(c, ea, alg_ubits(c->v[l])); }

#endif
