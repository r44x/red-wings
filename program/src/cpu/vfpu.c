/* The VFPU: 128 floats as 8 matrices of 4x4, addressed as singles, pairs, triples, quads (columns,
   or rows when the register's transpose bit is set) and matrices. Encodings from public VFPU
   documentation; conventions checked against the open-source SDK's own use (pspsdk libgum: its
   C and VFPU versions of the same functions) and the game's encodings (PCUP/knowledge/psp.md):
   - storage: v[m*16 + column*4 + row]; lv.q C(m,c,0) fills column c, rows 0-3
   - matrix products read the source matrix transposed: D = transpose(S) x T, as encoded (the
     assembler writes vmmul.q M200, M000, M100 as E000, giving a x b)
   - angles (vsin, vcos, vrot) are in quarter turns: sin(x * pi / 2)
   Instructions the game doesn't use stop the run with their word (ALG_STOP_VFPU). */
#include "cpu/allegrex.h"
#include "cpu/allegrex_ops.h"

#include <float.h>
#include <math.h>
#include <string.h>

#define VD (inst & 0x7F)
#define VS ((inst >> 8) & 0x7F)
#define VT ((inst >> 16) & 0x7F)

enum { PFXS = 0, PFXT = 1, PFXD = 2, CC = 3 };
#define PFX_IDENTITY 0xE4u   /* x y z w, nothing else */

static int vsize(uint32_t inst) { return 1 + (int)((inst >> 7) & 1) + 2 * (int)((inst >> 15) & 1); }

/* Element i of an n-lane vector register (allegrex_ops.h: the generated C computes it too). */
static int vidx(int reg, int n, int i) { return alg_vidx(reg, n, i); }

/* Vector j of an n x n matrix register. */
static int mvec(int reg, int j) { return (reg & ~3) | (((reg & 3) + j) & 3); }

static float fbits(uint32_t u) { return alg_fbits(u); }
static uint32_t ubits(float f) { return alg_ubits(f); }

static void read_raw(const alg_cpu *c, int reg, int n, float *out)
{
    for (int i = 0; i < n; i++) out[i] = c->v[vidx(reg, n, i)];
}

/* A source operand through its prefix (vpfxs / vpfxt): swizzle, absolute value, constants, negation. */
static void read_src(alg_cpu *c, int reg, int n, float *out, int which)
{
    static const float cst[8] = {0.0f, 1.0f, 2.0f, 0.5f, 3.0f, 1.0f / 3.0f, 0.25f, 1.0f / 6.0f};
    uint32_t pfx = c->vctl[which];
    float raw[4];
    int full = n < 4 ? 4 : n;
    if (pfx == PFX_IDENTITY) { read_raw(c, reg, n, out); return; }
    /* a swizzle may pick lanes past n: read them as the register's quad would */
    if (n == 1) { raw[0] = c->v[vidx(reg, 1, 0)]; for (int i = 1; i < 4; i++) raw[i] = raw[0]; }
    else for (int i = 0; i < full; i++) raw[i] = c->v[vidx(reg, i < n ? n : 4, i)];
    for (int i = 0; i < n; i++) {
        uint32_t swz = (pfx >> (2 * i)) & 3, ab = (pfx >> (8 + i)) & 1, k = (pfx >> (12 + i)) & 1, neg = (pfx >> (16 + i)) & 1;
        float f = k ? cst[swz + 4 * ab] : raw[swz];
        if (!k && ab) f = fabsf(f);
        if (neg) f = -f;
        out[i] = f;
    }
}

/* The destination through vpfxd: saturation and write masks. */
static void write_dst(alg_cpu *c, int reg, int n, const float *in)
{
    uint32_t pfx = c->vctl[PFXD];
    for (int i = 0; i < n; i++) {
        float f = in[i];
        uint32_t sat = (pfx >> (2 * i)) & 3;
        if ((pfx >> (8 + i)) & 1) continue;
        if (sat == 1) f = f != f ? 0.0f : f < 0.0f ? 0.0f : f > 1.0f ? 1.0f : f;
        else if (sat == 3) f = f != f ? 0.0f : f < -1.0f ? -1.0f : f > 1.0f ? 1.0f : f;
        c->v[vidx(reg, n, i)] = f;
    }
}

static void write_raw(alg_cpu *c, int reg, int n, const float *in)
{
    for (int i = 0; i < n; i++) c->v[vidx(reg, n, i)] = in[i];
}

/* prefixes apply to the next instruction only */
static void pfx_done(alg_cpu *c) { c->vctl[PFXS] = PFX_IDENTITY; c->vctl[PFXT] = PFX_IDENTITY; c->vctl[PFXD] = 0; }

static void unknown(alg_cpu *c, uint32_t inst)
{
    if (!c->stop) { c->stop = ALG_STOP_VFPU; c->stop_arg = inst; }
}

static float qsin(float x) { return sinf(x * 1.57079632679489662f); }
static float qcos(float x) { return cosf(x * 1.57079632679489662f); }

/* IEEE half to single */
static float half_to_float(uint32_t h)
{
    uint32_t s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 0x3FF;
    float f;
    if (e == 0) f = ldexpf((float)m, -24);
    else if (e == 31) f = m ? NAN : INFINITY;
    else f = ldexpf((float)(m | 0x400), (int)e - 25);
    return s ? -f : f;
}

static uint32_t float_to_half(float f)
{
    uint32_t u = ubits(f), s = (u >> 16) & 0x8000u;
    int e = (int)((u >> 23) & 0xFF) - 127 + 15;
    uint32_t m = u & 0x7FFFFFu;
    if (((u >> 23) & 0xFF) == 0xFF) return s | 0x7C00u | (m ? 0x200u : 0);
    if (e >= 31) return s | 0x7C00u;
    if (e <= 0) {
        if (e < -10) return s;
        m |= 0x800000u;
        return s | (m >> (14 - e));
    }
    return s | (uint32_t)e << 10 | (m >> 13);
}

static int32_t f2i_scaled(float f, int imm, int mode)
{
    double d = ldexp((double)f, imm), r;
    if (d != d) return 0x7FFFFFFF;
    switch (mode) {
    case 0: r = nearbyint(d); break;
    case 1: r = trunc(d); break;
    case 2: r = ceil(d); break;
    default: r = floor(d); break;
    }
    if (r >= 2147483647.0) return 0x7FFFFFFF;
    if (r <= -2147483648.0) return INT32_MIN;
    return (int32_t)r;
}

static bool vcmp_cond(uint32_t cond, float a, float b)
{
    switch (cond & 15) {
    case 0: return false;
    case 1: return a == b;
    case 2: return a < b;
    case 3: return a <= b;
    case 4: return true;
    case 5: return a != b;
    case 6: return a >= b;
    case 7: return a > b;
    case 8: return a == 0.0f;
    case 9: return a != a;
    case 10: return isinf(a);
    case 11: return a != a || isinf(a);
    case 12: return a != 0.0f;
    case 13: return a == a;
    case 14: return !isinf(a);
    default: return a == a && !isinf(a);
    }
}

/* ---- groups ---- */

static void vfpu0(alg_cpu *c, uint32_t inst)   /* 0x18: vadd vsub vsbn vdiv */
{
    int n = vsize(inst);
    float s[4], t[4], d[4];
    read_src(c, VS, n, s, PFXS);
    read_src(c, VT, n, t, PFXT);
    switch ((inst >> 23) & 7) {
    case 0: for (int i = 0; i < n; i++) d[i] = s[i] + t[i]; break;
    case 1: for (int i = 0; i < n; i++) d[i] = s[i] - t[i]; break;
    case 7: for (int i = 0; i < n; i++) d[i] = s[i] / t[i]; break;
    default: unknown(c, inst); return;
    }
    write_dst(c, VD, n, d);
    pfx_done(c);
}

static void vfpu1(alg_cpu *c, uint32_t inst)   /* 0x19: vmul vdot vscl vhdp vcrs vdet */
{
    int n = vsize(inst);
    float s[4], t[4], d[4] = {0};
    read_src(c, VS, n, s, PFXS);
    read_src(c, VT, ((inst >> 23) & 7) == 2 ? 1 : n, t, PFXT);   /* vscl: vt is a single */
    switch ((inst >> 23) & 7) {
    case 0: for (int i = 0; i < n; i++) d[i] = s[i] * t[i]; write_dst(c, VD, n, d); break;
    case 1: for (int i = 0; i < n; i++) d[0] += s[i] * t[i]; write_dst(c, VD, 1, d); break;
    case 2: for (int i = 0; i < n; i++) d[i] = s[i] * t[0]; write_dst(c, VD, n, d); break;
    case 4: for (int i = 0; i < n - 1; i++) d[0] += s[i] * t[i]; d[0] += t[n - 1]; write_dst(c, VD, 1, d); break;
    case 5:   /* vcrs.t: the first half of a cross product */
        if (n != 3) { unknown(c, inst); return; }
        d[0] = s[1] * t[2]; d[1] = s[2] * t[0]; d[2] = s[0] * t[1];
        write_dst(c, VD, 3, d);
        break;
    case 6:   /* vdet.p: only the pair form exists */
        if (n != 2) { unknown(c, inst); return; }
        d[0] = s[0] * t[1] - s[1] * t[0];
        write_dst(c, VD, 1, d);
        break;
    default: unknown(c, inst); return;
    }
    pfx_done(c);
}

static void vfpu3(alg_cpu *c, uint32_t inst)   /* 0x1B: vcmp vmin vmax vscmp vsge vslt */
{
    int n = vsize(inst);
    float s[4], t[4], d[4];
    read_src(c, VS, n, s, PFXS);
    read_src(c, VT, n, t, PFXT);
    switch ((inst >> 23) & 7) {
    case 0: {
        uint32_t cc = 0, any = 0, all = 1;
        for (int i = 0; i < n; i++) {
            bool r = vcmp_cond(inst & 15, s[i], t[i]);
            cc |= (uint32_t)r << i;
            any |= r;
            all &= r;
        }
        c->vctl[CC] = (c->vctl[CC] & ~0x3Fu) | cc | any << 4 | all << 5;
        pfx_done(c);
        return;
    }
    case 2: for (int i = 0; i < n; i++) d[i] = fminf(s[i], t[i]); break;
    case 3: for (int i = 0; i < n; i++) d[i] = fmaxf(s[i], t[i]); break;
    case 5: for (int i = 0; i < n; i++) d[i] = s[i] < t[i] ? -1.0f : s[i] > t[i] ? 1.0f : 0.0f; break;
    case 6: for (int i = 0; i < n; i++) d[i] = s[i] >= t[i] ? 1.0f : 0.0f; break;
    case 7: for (int i = 0; i < n; i++) d[i] = s[i] < t[i] ? 1.0f : 0.0f; break;
    default: unknown(c, inst); return;
    }
    write_dst(c, VD, n, d);
    pfx_done(c);
}

static void vfpu4_unary(alg_cpu *c, uint32_t inst)   /* 0x34 rs 0: vmov ... vrexp2 */
{
    int n = vsize(inst), op = (int)((inst >> 16) & 31);
    float s[4], d[4];
    read_src(c, VS, n, s, PFXS);
    for (int i = 0; i < n; i++) {
        float x = s[i];
        switch (op) {
        case 0: d[i] = x; break;
        case 1: d[i] = alg_vabs(x); break;
        case 2: d[i] = -x; break;
        case 3: d[i] = (i == (int)(VD & 3) % (n == 2 ? 2 : 4)) ? 1.0f : 0.0f; break;   /* vidt */
        case 4: d[i] = alg_vsat0(x); break;
        case 5: d[i] = alg_vsat1(x); break;
        case 6: d[i] = 0.0f; break;
        case 7: d[i] = 1.0f; break;
        case 16: d[i] = 1.0f / x; break;
        case 17: d[i] = 1.0f / sqrtf(x); break;
        case 18: d[i] = qsin(x); break;
        case 19: d[i] = qcos(x); break;
        case 20: d[i] = exp2f(x); break;
        case 21: d[i] = log2f(x); break;
        case 22: d[i] = sqrtf(x); break;
        case 23: d[i] = asinf(x) / 1.57079632679489662f; break;
        case 24: d[i] = -1.0f / x; break;
        case 26: d[i] = -qsin(x); break;
        case 28: d[i] = 1.0f / exp2f(x); break;
        default: unknown(c, inst); return;
        }
    }
    write_dst(c, VD, n, d);
    pfx_done(c);
}

/* The random number generator: the hardware's algorithm isn't documented, so a xorshift128 in the
   RCX control registers (8-11) stands in. Deterministic: the same run gives the same numbers. */
static void x_seed(alg_cpu *c, uint32_t seed)
{
    c->vctl[8] = seed ? seed : 0x3F800001u;
    c->vctl[9] = 0x6C078965u;
    c->vctl[10] = 0x9908B0DFu;
    c->vctl[11] = 0x12345678u;
}

static uint32_t x_next(alg_cpu *c)
{
    uint32_t t = c->vctl[8] ^ (c->vctl[8] << 11);
    c->vctl[8] = c->vctl[9];
    c->vctl[9] = c->vctl[10];
    c->vctl[10] = c->vctl[11];
    c->vctl[11] = c->vctl[11] ^ (c->vctl[11] >> 19) ^ t ^ (t >> 8);
    return c->vctl[11];
}

static void vfpu4_convert(alg_cpu *c, uint32_t inst)   /* 0x34 rs 1: vrnds/vrndi/vrndf, vf2h, vh2f, vuc2i, vi2uc ... */
{
    int n = vsize(inst), op = (int)((inst >> 16) & 31);
    float s[4], d[4];
    read_src(c, VS, n, s, PFXS);
    switch (op) {
    case 0: x_seed(c, ubits(s[0])); break;                                            /* vrnds */
    case 1: for (int i = 0; i < n; i++) d[i] = fbits(x_next(c)); write_raw(c, VD, n, d); break;   /* vrndi */
    case 2: case 3:                                                                    /* vrndf1 [1,2), vrndf2 [2,4) */
        for (int i = 0; i < n; i++) d[i] = fbits((0x3F800000u + (op == 3 ? 0x800000u : 0)) | (x_next(c) & 0x7FFFFFu));
        write_dst(c, VD, n, d);
        break;
    case 18: {   /* vf2h: pairs of floats to halves packed in one word */
        for (int i = 0; i < n / 2; i++) d[i] = fbits(float_to_half(s[2 * i]) | float_to_half(s[2 * i + 1]) << 16);
        write_dst(c, VD, n / 2 ? n / 2 : 1, d);
        break;
    }
    case 19: {   /* vh2f */
        for (int i = 0; i < n; i++) {
            uint32_t u = ubits(s[i]);
            d[2 * i] = half_to_float(u & 0xFFFF);
            d[2 * i + 1] = half_to_float(u >> 16);
        }
        if (n > 2) { unknown(c, inst); return; }
        write_dst(c, VD, n * 2, d);
        break;
    }
    case 24: {   /* vuc2i: one word of 4 bytes to 4 ints (byte * 0x01010101 >> 1) */
        uint32_t u = ubits(s[0]);
        for (int i = 0; i < 4; i++) { uint32_t b = (u >> (8 * i)) & 0xFF; d[i] = fbits((b * 0x01010101u) >> 1); }
        write_raw(c, VD, 4, d);
        break;
    }
    case 25: {   /* vc2i: signed bytes to the top of 4 ints */
        uint32_t u = ubits(s[0]);
        for (int i = 0; i < 4; i++) d[i] = fbits(((u >> (8 * i)) & 0xFF) << 24);
        write_raw(c, VD, 4, d);
        break;
    }
    case 26: case 27: {   /* vus2i / vs2i: halves to ints */
        for (int i = 0; i < n; i++) {
            uint32_t u = ubits(s[i]);
            d[2 * i] = fbits(op == 26 ? (u & 0xFFFF) << 15 : (u & 0xFFFF) << 16);
            d[2 * i + 1] = fbits(op == 26 ? (u >> 16) << 15 : (u >> 16) << 16);
        }
        if (n > 2) { unknown(c, inst); return; }
        write_raw(c, VD, n * 2, d);
        break;
    }
    case 28: case 29: {   /* vi2uc / vi2c: 4 ints to 4 bytes */
        uint32_t w = 0;
        if (n != 4) { unknown(c, inst); return; }
        for (int i = 0; i < 4; i++) {
            int32_t v = (int32_t)ubits(s[i]);
            uint32_t b = op == 28 ? (v < 0 ? 0 : (uint32_t)v >> 23) : (uint32_t)v >> 24;
            w |= (b & 0xFF) << (8 * i);
        }
        d[0] = fbits(w);
        write_raw(c, VD, 1, d);
        break;
    }
    case 30: case 31: {   /* vi2us / vi2s: ints to halves */
        for (int i = 0; i < n / 2; i++) {
            int32_t a = (int32_t)ubits(s[2 * i]), b = (int32_t)ubits(s[2 * i + 1]);
            uint32_t ha = op == 30 ? (a < 0 ? 0 : (uint32_t)a >> 15) : (uint32_t)a >> 16;
            uint32_t hb = op == 30 ? (b < 0 ? 0 : (uint32_t)b >> 15) : (uint32_t)b >> 16;
            d[i] = fbits((ha & 0xFFFF) | (hb & 0xFFFF) << 16);
        }
        if (n < 2) { unknown(c, inst); return; }
        write_raw(c, VD, n / 2, d);
        break;
    }
    default: unknown(c, inst); return;
    }
    pfx_done(c);
}

static void vfpu4_misc(alg_cpu *c, uint32_t inst)   /* 0x34 rs 2: vsrt, vbfy, vocp, vfad, vavg, vsgn, vt4444... */
{
    int n = vsize(inst), op = (int)((inst >> 16) & 31);
    float s[4], d[4] = {0};
    read_src(c, VS, n, s, PFXS);
    switch (op) {
    case 4: for (int i = 0; i < n; i++) d[i] = 1.0f - s[i]; write_dst(c, VD, n, d); break;   /* vocp */
    case 6: for (int i = 0; i < n; i++) d[0] += s[i]; write_dst(c, VD, 1, d); break;          /* vfad */
    case 7: for (int i = 0; i < n; i++) d[0] += s[i]; d[0] /= (float)n; write_dst(c, VD, 1, d); break;   /* vavg */
    case 10: for (int i = 0; i < n; i++) d[i] = s[i] > 0.0f ? 1.0f : s[i] < 0.0f ? -1.0f : 0.0f; write_dst(c, VD, n, d); break;   /* vsgn */
    case 2: if (n < 2) { unknown(c, inst); return; }                                                /* vbfy1 */
        d[0] = s[0] + s[1]; d[1] = s[0] - s[1];
        if (n == 4) { d[2] = s[2] + s[3]; d[3] = s[2] - s[3]; }
        write_dst(c, VD, n, d);
        break;
    case 3: if (n != 4) { unknown(c, inst); return; }                                               /* vbfy2 */
        d[0] = s[0] + s[2]; d[1] = s[1] + s[3]; d[2] = s[0] - s[2]; d[3] = s[1] - s[3];
        write_dst(c, VD, 4, d);
        break;
    default: unknown(c, inst); return;
    }
    pfx_done(c);
}

static void vcst(alg_cpu *c, uint32_t inst)   /* 0x34 rs 3 */
{
    static const float k[32] = {
        0.0f, FLT_MAX, 1.41421356f, 0.70710678f, 1.12837917f, 0.63661977f, 0.31830989f, 0.78539816f,
        1.57079633f, 3.14159265f, 2.71828183f, 1.44269504f, 0.43429448f, 0.69314718f, 2.30258509f, 6.28318531f,
        0.52359878f, 0.30103000f, 3.32192809f, 0.86602540f};
    int n = vsize(inst);
    float d[4];
    for (int i = 0; i < n; i++) d[i] = k[(inst >> 16) & 31];
    write_dst(c, VD, n, d);
    pfx_done(c);
}

static void vf2i_family(alg_cpu *c, uint32_t inst, int mode)   /* vf2in/iz/iu/id: float * 2^imm to int */
{
    int n = vsize(inst), imm = (int)((inst >> 16) & 31);
    float s[4], d[4];
    read_src(c, VS, n, s, PFXS);
    for (int i = 0; i < n; i++) d[i] = fbits((uint32_t)f2i_scaled(s[i], imm, mode));
    write_raw(c, VD, n, d);   /* integers: no saturation prefix, masks only */
    pfx_done(c);
}

static void vi2f(alg_cpu *c, uint32_t inst)
{
    int n = vsize(inst), imm = (int)((inst >> 16) & 31);
    float s[4], d[4];
    read_src(c, VS, n, s, PFXS);
    for (int i = 0; i < n; i++) d[i] = ldexpf((float)(int32_t)ubits(s[i]), -imm);
    write_dst(c, VD, n, d);
    pfx_done(c);
}

static void vcmov(alg_cpu *c, uint32_t inst)
{
    int n = vsize(inst), bit = (int)((inst >> 16) & 7);
    bool want = !((inst >> 19) & 1);   /* vcmovt: move if true; vcmovf: if false */
    float s[4], d[4];
    read_src(c, VS, n, s, PFXS);
    read_raw(c, VD, n, d);
    for (int i = 0; i < n; i++) {
        bool cc = bit < 6 ? (c->vctl[CC] >> bit) & 1 : (c->vctl[CC] >> i) & 1;
        if (bit == 7) cc = false;
        if (cc == want) d[i] = s[i];
    }
    write_dst(c, VD, n, d);
    pfx_done(c);
}

static void vfpu4(alg_cpu *c, uint32_t inst)   /* 0x34 */
{
    switch ((inst >> 21) & 31) {
    case 0: vfpu4_unary(c, inst); break;
    case 1: vfpu4_convert(c, inst); break;
    case 2: vfpu4_misc(c, inst); break;
    case 3: vcst(c, inst); break;
    case 0x10: vf2i_family(c, inst, 0); break;
    case 0x11: vf2i_family(c, inst, 1); break;
    case 0x12: vf2i_family(c, inst, 2); break;
    case 0x13: vf2i_family(c, inst, 3); break;
    case 0x14: vi2f(c, inst); break;
    case 0x15: vcmov(c, inst); break;
    default: unknown(c, inst); break;
    }
}

static void vfpu5(alg_cpu *c, uint32_t inst)   /* 0x37: prefixes, viim, vfim */
{
    switch ((inst >> 23) & 7) {
    case 0: case 1: c->vctl[PFXS] = inst & 0xFFFFF; break;
    case 2: case 3: c->vctl[PFXT] = inst & 0xFFFFF; break;
    case 4: case 5: c->vctl[PFXD] = inst & 0xFFF; break;
    case 6: { float d = (float)(int16_t)(inst & 0xFFFF); write_dst(c, VT, 1, &d); pfx_done(c); break; }
    default: { float d = half_to_float(inst & 0xFFFF); write_dst(c, VT, 1, &d); pfx_done(c); break; }
    }
}

static void vfpu6(alg_cpu *c, uint32_t inst)   /* 0x3C: matrices, vrot, vcrsp/vqmul */
{
    int n = vsize(inst), sub = (int)((inst >> 23) & 7);
    float a[4][4], b[4][4], d[4][4], v[4], r[4];
    switch (sub) {
    case 0:   /* vmmul: D = transpose(S) x T */
        for (int i = 0; i < n; i++) { read_raw(c, mvec(VS, i), n, a[i]); read_raw(c, mvec(VT, i), n, b[i]); }
        for (int j = 0; j < n; j++)
            for (int i = 0; i < n; i++) {
                float s = 0.0f;
                for (int k = 0; k < n; k++) s += a[i][k] * b[j][k];
                d[j][i] = s;
            }
        for (int j = 0; j < n; j++) write_raw(c, mvec(VD, j), n, d[j]);
        break;
    case 1: case 2: case 3: {   /* vtfmN (vector size N) / vhtfmN (size N-1, w = 1): d[i] = dot(S vector i, v) */
        int m = sub + 1;
        bool homog = n == m - 1;
        if (n != m && !homog) { unknown(c, inst); return; }
        read_src(c, VT, n, v, PFXT);
        if (homog) v[m - 1] = 1.0f;
        for (int i = 0; i < m; i++) {
            read_raw(c, mvec(VS, i), m, a[i]);
            r[i] = 0.0f;
            for (int k = 0; k < m; k++) r[i] += a[i][k] * v[k];
        }
        write_dst(c, VD, m, r);
        break;
    }
    case 4: {   /* vmscl */
        float t;
        read_raw(c, VT, 1, &t);
        for (int i = 0; i < n; i++) {
            read_raw(c, mvec(VS, i), n, a[i]);
            for (int k = 0; k < n; k++) a[i][k] *= t;
            write_raw(c, mvec(VD, i), n, a[i]);
        }
        break;
    }
    case 5: {   /* vcrsp.t (cross product) / vqmul.q (quaternion product) */
        float s[4], t[4];
        read_src(c, VS, n, s, PFXS);
        read_src(c, VT, n, t, PFXT);
        if (n == 3) {
            r[0] = s[1] * t[2] - s[2] * t[1];
            r[1] = s[2] * t[0] - s[0] * t[2];
            r[2] = s[0] * t[1] - s[1] * t[0];
        } else if (n == 4) {
            r[0] = s[0] * t[3] + s[1] * t[2] - s[2] * t[1] + s[3] * t[0];
            r[1] = -s[0] * t[2] + s[1] * t[3] + s[2] * t[0] + s[3] * t[1];
            r[2] = s[0] * t[1] - s[1] * t[0] + s[2] * t[3] + s[3] * t[2];
            r[3] = -s[0] * t[0] - s[1] * t[1] - s[2] * t[2] + s[3] * t[3];
        } else { unknown(c, inst); return; }
        write_dst(c, VD, n, r);
        break;
    }
    case 7:
        if ((inst >> 21) & 1) {   /* vrot: cos and sin of the angle in quarter turns, placed by imm5 */
            uint32_t imm = (inst >> 16) & 31;
            /* cosine's lane in bits 0-1, sine's in 2-3: the game's pairs (imm 4 with 17, 9 with 22, 24
               with 2) form rotation columns only this way round (DESIGN.md, "vrot") */
            int ci = (int)(imm & 3), si = (int)((imm >> 2) & 3);
            float ang, sn, cs;
            read_src(c, VS, 1, &ang, PFXS);
            sn = qsin(ang);
            cs = qcos(ang);
            if (imm & 16) sn = -sn;
            for (int i = 0; i < n; i++) r[i] = si == ci ? (i == ci ? cs : sn) : (i == ci ? cs : i == si ? sn : 0.0f);
            write_dst(c, VD, n, r);
            break;
        }
        switch ((inst >> 16) & 31) {
        case 0:   /* vmmov */
            for (int i = 0; i < n; i++) read_raw(c, mvec(VS, i), n, d[i]);
            for (int i = 0; i < n; i++) write_raw(c, mvec(VD, i), n, d[i]);
            break;
        case 3: case 6: case 7:   /* vmidt, vmzero, vmone */
            for (int i = 0; i < n; i++) {
                for (int k = 0; k < n; k++)
                    d[i][k] = ((inst >> 16) & 31) == 3 ? (i == k ? 1.0f : 0.0f) : ((inst >> 16) & 31) == 7 ? 1.0f : 0.0f;
                write_raw(c, mvec(VD, i), n, d[i]);
            }
            break;
        default: unknown(c, inst); return;
        }
        break;
    default: unknown(c, inst); return;
    }
    pfx_done(c);
}

/* Loads and stores: lv.s / sv.s (any alignment of 4), lv.q / sv.q (16), as allegrex_ops.h does them. */
static void vmem(alg_cpu *c, uint32_t inst, uint32_t op)
{
    uint32_t ea = c->r[(inst >> 21) & 31] + (uint32_t)(int32_t)(int16_t)(inst & 0xFFFC);
    if (op == 0x32 || op == 0x3A) {
        int l = vidx((int)(((inst >> 16) & 31) | (inst & 3) << 5), 1, 0);
        if (op == 0x32) alg_lvs(c, ea, l);
        else alg_svs(c, ea, l);
        return;
    }
    {
        int reg = (int)(((inst >> 16) & 31) | (inst & 1) << 5);
        int l0 = vidx(reg, 4, 0), l1 = vidx(reg, 4, 1), l2 = vidx(reg, 4, 2), l3 = vidx(reg, 4, 3);
        if (op == 0x36) alg_lvq(c, ea, l0, l1, l2, l3);
        else alg_svq(c, ea, l0, l1, l2, l3);
    }
}

/* mfv / mfvc / mtv / mtvc (COP2 rs 3 and 7) */
void alg_vfpu_move(alg_cpu *c, uint32_t inst)
{
    uint32_t rt = (inst >> 16) & 31, reg = inst & 0xFF, rs = (inst >> 21) & 31;
    if (rs == 3) {
        uint32_t v = reg < 128 ? ubits(c->v[vidx((int)reg, 1, 0)]) : c->vctl[reg & 15];
        if (rt) c->r[rt] = v;
    } else {
        if (reg < 128) c->v[vidx((int)reg, 1, 0)] = fbits(c->r[rt]);
        else c->vctl[reg & 15] = c->r[rt];
    }
}

void alg_vfpu_reset(alg_cpu *c)
{
    memset(c->v, 0, sizeof c->v);
    memset(c->vctl, 0, sizeof c->vctl);
    pfx_done(c);
    x_seed(c, 0);
}

void alg_vfpu(alg_cpu *c, uint32_t inst)
{
    uint32_t op = inst >> 26;
    switch (op) {
    case 0x18: vfpu0(c, inst); break;
    case 0x19: vfpu1(c, inst); break;
    case 0x1B: vfpu3(c, inst); break;
    case 0x34: vfpu4(c, inst); break;
    case 0x37: vfpu5(c, inst); break;
    case 0x3C: vfpu6(c, inst); break;
    case 0x32: case 0x3A: case 0x36: case 0x3E: vmem(c, inst, op); break;
    case 0x3F: if ((inst >> 16) == 0xFFFF) break; unknown(c, inst); break;   /* vnop, vsync, vflush */
    default: unknown(c, inst); break;
    }
}
