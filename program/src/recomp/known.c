#include "recomp/known.h"

#include "core/log.h"

#include <stdlib.h>
#include <string.h>

/* Each routine is recognised by the FNV-1a hash of its instruction words (little-endian bytes), with
   the low halves of the words loading a table's address left out (they differ between versions).
   The hashes are of the USA 1.00 code (ULUS10560); the routines are the game's own copies of the C
   library's strlen, strcasecmp (the ctype table's "upper case" bit, 1) and memcpy (a byte at a time)
   and a SHA-256 compression function (the 64 round constants read from a table; FIPS 180-4). */
typedef struct {
    const char *name;
    uint32_t words;
    uint64_t hash;
    int lui, addiu;   /* the words loading the parameter (lui hi, addiu lo), or -1 */
} known_def;

static const known_def defs[KNOWN_COUNT] = {
    {"none", 0, 0, -1, -1},
    {"strlen", 9, 0xF8368D5408A53F4DULL, -1, -1},          /* USA 0x089FFEEC */
    {"strcasecmp", 46, 0x7A5B64ABA46FDE66ULL, 0, 1},       /* USA 0x089FFD60; the ctype table */
    {"sha256_block", 282, 0x8B8600B24EE74DF9ULL, 40, 41},  /* USA 0x08A062F0; the round constants */
    {"memcpy", 16, 0x84582D2AF20FFD33ULL, -1, -1},         /* USA 0x089FFA28 */
    {"memcpy_loop", 0, 0, -1, -1},                         /* memcpy resumed at its loop (+0x18) */
};

enum { MEMCPY_LOOP = 0x18, MEMCPY_END = 0x38 };

int known_resume(int id, uint32_t *off)
{
    if (id != KNOWN_MEMCPY) return KNOWN_NONE;
    *off = MEMCPY_LOOP;
    return KNOWN_MEMCPY_LOOP;
}

int known_match(const uint32_t *w, size_t n, uint32_t *param)
{
    for (int id = 1; id < KNOWN_COUNT; id++) {
        const known_def *d = &defs[id];
        uint64_t h = 0xCBF29CE484222325ull;
        if (!d->words || n < d->words) continue;
        for (uint32_t i = 0; i < d->words; i++) {
            uint32_t x = w[i];
            if ((int)i == d->lui || (int)i == d->addiu) x &= 0xFFFF0000u;
            for (int k = 0; k < 4; k++) h = (h ^ (x >> (8 * k) & 0xFFu)) * 0x100000001B3ull;
        }
        if (h != d->hash) continue;
        *param = d->lui >= 0 ? (w[d->lui] << 16) + (uint32_t)(int32_t)(int16_t)(w[d->addiu] & 0xFFFFu) : 0;
        return id;
    }
    return KNOWN_NONE;
}

const char *known_name(int id) { return id > 0 && id < KNOWN_COUNT ? defs[id].name : "none"; }

/* ---- what a call leaves: every register, the instruction count, the bytes written ---- */

enum { AT = 1, V0 = 2, V1 = 3, A0 = 4, A1 = 5, A2 = 6, A3 = 7, T0 = 8, T1 = 9, T2 = 10, T3 = 11, T4 = 12,
       T5 = 13, T6 = 14, T7 = 15, T8 = 24, T9 = 25, SP = 29, RA = 31 };

typedef struct {
    uint32_t r[32];
    uint64_t steps;
    uint32_t pc;                     /* where it stops: 0 for the return (ra) */
    int nw;
    struct { uint32_t addr, n; uint8_t data[256]; } w[2];
    uint32_t cp_dst, cp_src, cp_n;   /* and a copy, a byte at a time forwards (memcpy) */
} known_out;

static uint8_t *host(const alg_cpu *c, uint32_t a)
{
    uint8_t *p = c->page[(a & 0x1FFFFFFFu) >> ALG_PAGE_BITS];
    return p ? p + (a & ((1u << ALG_PAGE_BITS) - 1u)) : NULL;
}

/* lb / lbu: false when unmapped */
static bool lb(const alg_cpu *c, uint32_t a, uint32_t *v)
{
    const uint8_t *p = host(c, a);
    if (!p) return false;
    *v = (uint32_t)(int32_t)(int8_t)*p;
    return true;
}

static bool lbu(const alg_cpu *c, uint32_t a, uint32_t *v)
{
    const uint8_t *p = host(c, a);
    if (!p) return false;
    *v = *p;
    return true;
}

static bool lw(const alg_cpu *c, uint32_t a, uint32_t *v)
{
    const uint8_t *p = host(c, a);
    if (!p || (a & 3)) return false;
    memcpy(v, p, 4);
    return true;
}

static uint32_t rotr(uint32_t x, int s) { return x >> s | x << (32 - s); }

/* strlen (USA 0x089FFEEC):
     lb a2,0(a0); beq a2,zero,end; or a1,a0,zero; addiu a0,a0,1
     loop: lb a2,0(a0); bnel a2,zero,loop; addiu a0,a0,1   (the delay slot only when taken)
     end: jr ra; subu v0,a0,a1
   3 L + 5 instructions for a string of L bytes. */
static bool run_strlen(const alg_cpu *c, known_out *o)
{
    uint32_t a = c->r[A0], len = 0;
    for (;;) {
        const uint8_t *p = host(c, a + len), *z;
        uint32_t avail = (1u << ALG_PAGE_BITS) - ((a + len) & ((1u << ALG_PAGE_BITS) - 1u));
        if (!p || len > (1u << 24)) return false;
        z = memchr(p, 0, avail);
        if (z) { len += (uint32_t)(z - p); break; }
        len += avail;
    }
    o->r[A2] = 0;
    o->r[A1] = a;
    o->r[A0] = a + len;
    o->r[V0] = len;
    o->steps = 3ull * len + 5;
    return true;
}

/* strcasecmp (USA 0x089FFD60), each instruction as the game's code runs it (n counts them); a2 is
   the ctype table + 1, whose bit 1 marks an upper-case letter (+32 makes it lower case). */
static bool run_strcasecmp(const alg_cpu *c, uint32_t table, known_out *o)
{
    uint32_t a0 = c->r[A0], a1 = c->r[A1], a2, a3, t0 = c->r[T0], t1 = c->r[T1], v0;
    uint64_t n = 0;
    a2 = table; n += 2;                                   /* lui, addiu */
    if (!lb(c, a0, &a3)) return false;
    n++;                                                  /* lb a3,0(a0) */
    a2 += 1; n++;
    for (;;) {
        n += 2; t0 = a2 + a3;                             /* beq a3,zero,DC8; delay addu t0,a2,a3 */
        if (a3 == 0) { a3 = a1; n++; break; }             /* DC8: or a3,a1,zero */
        if (!lb(c, t0, &t0)) return false;
        n++;
        t0 &= 1; n++;
        n += 2;                                           /* beq t0,zero,D90; nop */
        if (t0) { n += 2; a3 += 32; }                     /* beq zero,zero,D90; delay addiu a3,a3,32 */
        if (!lb(c, a1, &t0)) return false;
        n++;
        t1 = a2 + t0; n++;
        if (!lb(c, t1, &t1)) return false;
        n++;
        t1 &= 1; n++;
        n += 2;                                           /* beq t1,zero,DB0; nop */
        if (t1) { n += 2; t0 += 32; }
        n += 2;                                           /* bne a3,t0,DCC; delay or a3,a1,zero */
        {
            bool ne = a3 != t0;
            a3 = a1;
            if (ne) break;
        }
        a0++; n++;
        a1++; n++;
        n += 2;                                           /* beq zero,zero,D70; delay lb a3,0(a0) */
        if (!lb(c, a0, &a3)) return false;
    }
    /* DCC */
    if (!lbu(c, a0, &a1)) return false;
    n++;
    a0 = a2 + a1; n++;
    if (!lb(c, a0, &t0)) return false;
    n++;
    if (!lbu(c, a3, &a0)) return false;
    n++;
    a3 = t0 & 1; n++;
    n += 2;                                               /* beq a3,zero,DF0; nop */
    if (a3) { n += 2; a1 += 32; }
    a2 = a2 + a0; n++;
    if (!lb(c, a2, &a2)) return false;
    n++;
    a2 &= 1; n++;
    n += 2; v0 = a1 - a0;                                 /* beq a2,zero,E10; delay subu v0,a1,a0 */
    if (a2 == 0) n += 2;                                  /* E10: jr ra; nop */
    else { v0 = a0 + 32; n++; n += 2; v0 = a1 - v0; }     /* addiu v0,a0,32; jr ra; delay subu v0,a1,v0 */
    o->r[A0] = a0; o->r[A1] = a1; o->r[A2] = a2; o->r[A3] = a3;
    o->r[T0] = t0; o->r[T1] = t1; o->r[V0] = v0;
    o->steps = n;
    return true;
}

/* SHA-256's compression of one 64-byte block (USA 0x08A062F0): a0 the block's 16 words (as loaded),
   a1 the 8 state words, updated; the message schedule W[0..63] in a 256-byte frame below sp; the 64
   round constants at k. 2,843 instructions, whatever the data. What the registers hold after:
   t0-t7 the new state, at, v1, a0, a2, a3, t8, t9 the old state's words 0 and 2 to 7, v0 0. */
static bool run_sha256_block(const alg_cpu *c, uint32_t k, known_out *o)
{
    uint32_t w[64], s[8], K[64], a, b, cc, d, e, f, g, h;
    uint32_t in = c->r[A0], st = c->r[A1], sp = c->r[SP] - 256;
    for (int i = 0; i < 16; i++) if (!lw(c, in + 4 * (uint32_t)i, &w[i])) return false;
    for (int i = 0; i < 8; i++) if (!lw(c, st + 4 * (uint32_t)i, &s[i])) return false;
    for (int i = 0; i < 64; i++) if (!lw(c, k + 4 * (uint32_t)i, &K[i])) return false;
    for (uint32_t i = 0; i < 256; i += 4) if (!host(c, sp + i) || (sp & 3)) return false;
    for (int i = 16; i < 64; i++) {
        uint32_t x = w[i - 15], y = w[i - 2];
        w[i] = w[i - 16] + w[i - 7] + (rotr(x, 7) ^ rotr(x, 18) ^ x >> 3) + (rotr(y, 17) ^ rotr(y, 19) ^ y >> 10);
    }
    a = s[0]; b = s[1]; cc = s[2]; d = s[3]; e = s[4]; f = s[5]; g = s[6]; h = s[7];
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = h + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + (((f ^ g) & e) ^ g) + K[i] + w[i];
        uint32_t t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + (((a | b) & cc) | (a & b));
        h = g; g = f; f = e; e = d + t1; d = cc; cc = b; b = a; a = t1 + t2;
    }
    o->r[T0] = s[0] + a; o->r[T1] = s[1] + b; o->r[T2] = s[2] + cc; o->r[T3] = s[3] + d;
    o->r[T4] = s[4] + e; o->r[T5] = s[5] + f; o->r[T6] = s[6] + g; o->r[T7] = s[7] + h;
    o->r[AT] = s[0]; o->r[V0] = 0; o->r[V1] = s[2]; o->r[A0] = s[3]; o->r[A2] = s[4]; o->r[A3] = s[5];
    o->r[T8] = s[6]; o->r[T9] = s[7];
    o->nw = 2;
    o->w[0].addr = sp;
    o->w[0].n = 256;
    memcpy(o->w[0].data, w, 256);
    o->w[1].addr = st;
    o->w[1].n = 32;
    memcpy(o->w[1].data, &o->r[T0], 32);
    o->steps = 2843;
    return true;
}

/* every page of a .. a + n - 1 mapped */
static bool mapped(const alg_cpu *c, uint32_t a, uint32_t n)
{
    uint32_t pg = 1u << ALG_PAGE_BITS;
    if (!n) return true;
    if (a + n < a) return false;
    for (uint32_t x = a & ~(pg - 1u); x < a + n && x >= (a & ~(pg - 1u)); x += pg)
        if (!host(c, x)) return false;
    return true;
}

/* memcpy (USA 0x089FFA28): a3 the destination, a1 the source, a byte at a time forwards (lb, sb):
     or a3,a0,zero; or v0,a0,zero; or t0,a2,zero; addiu a0,a2,-1; beq t0,zero,end; or a2,a0,zero
     loop: lb t0,0(a1); addiu a1,a1,1; sb t0,0(a3); or t0,a0,zero; addiu a0,a2,-1; addiu a3,a3,1;
           bne t0,zero,loop; or a2,a0,zero
     end: jr ra; nop
   8 n + 8 instructions for n bytes. At the loop's head, with m bytes left: a1 and a3 the next bytes,
   a0 = a2 = m - 1 and t0 = m; after, a0 and a2 hold -1 and t0 0. The generated code checks the budget
   at each block (the 6 instructions before the loop, each 8-instruction pass, the 2 of the return)
   and stops before one that doesn't fit, at its first instruction: so does this. */
static bool memcpy_from(const alg_cpu *c, known_out *o, uint32_t entry, uint32_t dst, uint32_t src, uint32_t m,
                        uint64_t done, uint64_t budget)
{
    uint64_t k = m;
    if (m > (1u << 24) || !mapped(c, dst, m) || !mapped(c, src, m)) return false;
    if (done + 8ull * m > budget) k = (budget - done) / 8;
    o->r[A3] = dst + (uint32_t)k;
    o->r[A1] = src + (uint32_t)k;
    o->r[T0] = m - (uint32_t)k;
    o->r[A0] = o->r[A2] = m - 1u - (uint32_t)k;
    o->cp_dst = dst;
    o->cp_src = src;
    o->cp_n = (uint32_t)k;
    o->steps = done + 8 * k;
    if (k < m) o->pc = entry + MEMCPY_LOOP;
    else if (o->steps + 2 > budget) o->pc = entry + MEMCPY_END;
    else o->steps += 2;
    return true;
}

static bool run_memcpy(const alg_cpu *c, known_out *o, uint64_t budget)
{
    uint32_t dst = c->r[A0];
    if (budget < 6) return false;
    o->r[V0] = dst;
    return memcpy_from(c, o, c->pc, dst, c->r[A1], c->r[A2], 6, budget);
}

static bool run_memcpy_loop(const alg_cpu *c, known_out *o, uint64_t budget)
{
    uint32_t m = c->r[A0] + 1u;
    if (c->r[A0] != c->r[A2] || !m || budget < 8) return false;
    return memcpy_from(c, o, c->pc - MEMCPY_LOOP, c->r[A3], c->r[A1], m, 0, budget);
}

/* the copy: by pages where the two don't overlap, else a byte at a time as the game's loop does */
static void do_copy(alg_cpu *c, uint32_t dst, uint32_t src, uint32_t n)
{
    uint32_t pg = 1u << ALG_PAGE_BITS;
    if (dst - src >= n && src - dst >= n) {
        while (n) {
            uint32_t k = n, kd = pg - (dst & (pg - 1u)), ks = pg - (src & (pg - 1u));
            if (k > kd) k = kd;
            if (k > ks) k = ks;
            memcpy(host(c, dst), host(c, src), k);
            dst += k; src += k; n -= k;
        }
    } else {
        for (uint32_t i = 0; i < n; i++) *host(c, dst + i) = *host(c, src + i);
    }
}

static bool compute(const alg_cpu *c, int id, uint32_t param, known_out *o)
{
    uint64_t budget = c->step_end > c->steps ? c->step_end - c->steps : 0;
    memcpy(o->r, c->r, sizeof o->r);
    o->nw = 0;
    o->cp_n = 0;
    o->pc = 0;
    switch (id) {
    case KNOWN_STRLEN: return run_strlen(c, o);
    case KNOWN_STRCASECMP: return run_strcasecmp(c, param, o);
    case KNOWN_SHA256_BLOCK: return run_sha256_block(c, param, o);
    case KNOWN_MEMCPY: return run_memcpy(c, o, budget);
    case KNOWN_MEMCPY_LOOP: return run_memcpy_loop(c, o, budget);
    default: return false;
    }
}

static void put(alg_cpu *c, uint32_t a, const uint8_t *src, uint32_t n)
{
    for (uint32_t i = 0; i < n; i += 4) memcpy(host(c, a + i), src + i, 4);
}

/* RW_KNOWN_CHECK: the generated code runs as well, and must leave the same */
static int checking = -1;
static bool in_check;
static unsigned check_calls[KNOWN_COUNT], check_bad[KNOWN_COUNT];

static void check(alg_cpu *c, int id, const known_out *o)
{
    uint32_t i = (c->pc - c->native_base) >> 2, ret = o->pc ? o->pc : c->r[RA];
    uint64_t before = c->steps;
    alg_native_fn fn = c->native && i < c->native_count ? c->native[i] : NULL;
    bool bad = false;
    uint8_t *want = NULL;
    if (!fn) return;
    if (o->cp_n && o->cp_dst - o->cp_src >= o->cp_n && o->cp_src - o->cp_dst >= o->cp_n) {
        want = malloc(o->cp_n);   /* what the copy must leave (no overlap: the source as it is) */
        if (want)
            for (uint32_t b = 0; b < o->cp_n; b++) want[b] = *host(c, o->cp_src + b);
    }
    in_check = true;
    c->native_depth++;
    fn(c);
    c->native_depth--;
    in_check = false;
    if (c->stop) { free(want); return; }
    if (c->pc != ret) bad = true;
    check_calls[id]++;
    if (c->steps - before != o->steps) bad = true;
    for (int r = 1; r < 32; r++) if (r != RA && c->r[r] != o->r[r]) bad = true;
    for (int k = 0; k < o->nw; k++)
        for (uint32_t b = 0; b < o->w[k].n; b++) {
            const uint8_t *p = host(c, o->w[k].addr + b);
            if (!p || *p != o->w[k].data[b]) bad = true;
        }
    if (want) {
        for (uint32_t b = 0; b < o->cp_n; b++) if (*host(c, o->cp_dst + b) != want[b]) bad = true;
        free(want);
    }
    if (bad && check_bad[id]++ < 20) {
        LOGW(SUB_CPU, "known routine %s differs: pc %08X (native %08X), steps %llu (native %llu); registers:",
             known_name(id), c->pc, ret, (unsigned long long)(c->steps - before), (unsigned long long)o->steps);
        for (int r = 1; r < 32; r++)
            if (r != RA && c->r[r] != o->r[r]) LOGW(SUB_CPU, "  r%d %08X (native %08X)", r, c->r[r], o->r[r]);
    }
    if ((check_calls[id] & 0xFFFF) == 1 || (bad && check_bad[id] <= 20))
        LOGI(SUB_CPU, "known routine %s: %u calls checked, %u differ", known_name(id), check_calls[id], check_bad[id]);
}

bool known_run(alg_cpu *c, int id, uint32_t param)
{
    known_out o;
    if (in_check) return false;
    if (checking < 0) {
        const char *e = getenv("RW_KNOWN_CHECK");
        checking = e && *e && *e != '0';
    }
    if (!compute(c, id, param, &o) || c->steps + o.steps > c->step_end || (o.pc && !o.steps)) return false;
    if (checking) {
        check(c, id, &o);
        return true;
    }
    for (int k = 0; k < o.nw; k++) put(c, o.w[k].addr, o.w[k].data, o.w[k].n);
    if (o.cp_n) do_copy(c, o.cp_dst, o.cp_src, o.cp_n);
    memcpy(c->r, o.r, sizeof o.r);
    c->r[0] = 0;
    c->steps += o.steps;
    c->pc = o.pc ? o.pc : c->r[RA];
    c->npc = c->pc + 4;
    return true;
}
