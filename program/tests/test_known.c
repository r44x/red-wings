/* The known routines (recomp/known.c) against the interpreter: strlen and memcpy, assembled here as
   the game's copies are written (known.c's comments; recognised by known_match, so they are the same
   words), run on strings and copies of many sizes, across pages and overlapping. Every register, the
   step count and the memory must match the interpreter's. memcpy also runs in short time slices: it
   must stop where the generated code would (before a block that doesn't fit: the 6 instructions
   before its loop, each 8-instruction pass, the 2 of its return), as the interpreter is after the
   same number of instructions, and finish from there. No game data. */
#include "test.h"

#include "cpu/allegrex.h"
#include "recomp/known.h"

#include <stdint.h>

#define CODE 0x08800000u
#define DATA 0x08900000u    /* two pages, so strings and copies can cross between them */
#define STRLEN_AT CODE
#define MEMCPY_AT (CODE + 0x100u)
#define RET (CODE + 0x800u)

static uint8_t code[0x10000], data[2][0x10000];
static alg_cpu ca, cb;

static uint32_t I(uint32_t op, uint32_t rs, uint32_t rt, int32_t imm) { return op << 26 | rs << 21 | rt << 16 | ((uint32_t)imm & 0xFFFFu); }
static uint32_t R(uint32_t rs, uint32_t rt, uint32_t rd, uint32_t f) { return rs << 21 | rt << 16 | rd << 11 | f; }

static void put_words(uint32_t at, const uint32_t *w, int n)
{
    for (int i = 0; i < n; i++) {
        uint8_t *p = code + (at - CODE) + 4 * (uint32_t)i;
        p[0] = (uint8_t)w[i]; p[1] = (uint8_t)(w[i] >> 8); p[2] = (uint8_t)(w[i] >> 16); p[3] = (uint8_t)(w[i] >> 24);
    }
}

static void map(alg_cpu *c)
{
    memset(c->page, 0, sizeof c->page);
    c->page[(CODE & 0x1FFFFFFFu) >> ALG_PAGE_BITS] = code;
    c->page[(DATA & 0x1FFFFFFFu) >> ALG_PAGE_BITS] = data[0];
    c->page[((DATA & 0x1FFFFFFFu) >> ALG_PAGE_BITS) + 1] = data[1];
}

/* both CPUs at pc with the same registers (a0..a2 as given, the rest made up), returning to RET */
static void start(uint32_t pc, uint32_t a0, uint32_t a1, uint32_t a2)
{
    alg_reset(&ca, pc);
    map(&ca);
    for (int r = 1; r < 32; r++) ca.r[r] = 0x01010101u * (uint32_t)r;
    ca.r[4] = a0;
    ca.r[5] = a1;
    ca.r[6] = a2;
    ca.r[31] = RET;
    ca.step_end = UINT64_MAX / 2;
    cb = ca;
}

/* the interpreter, n instructions or (n = 0) to the return */
static void interp(alg_cpu *c, uint64_t n)
{
    uint64_t end = c->steps + n;
    while (n ? c->steps < end : c->pc != RET) {
        alg_step(c);
        if (c->stop) break;
    }
}

static bool same(const alg_cpu *a, const alg_cpu *b, const char *what, uint32_t n)
{
    bool ok = a->pc == b->pc && a->steps == b->steps && memcmp(a->r, b->r, sizeof a->r) == 0;
    if (!ok) {
        fprintf(stderr, "%s %u: pc %08X / %08X, steps %llu / %llu\n", what, n, a->pc, b->pc,
                (unsigned long long)a->steps, (unsigned long long)b->steps);
        for (int r = 0; r < 32; r++)
            if (a->r[r] != b->r[r]) fprintf(stderr, "  r%d %08X / %08X\n", r, a->r[r], b->r[r]);
    }
    return ok;
}

static uint8_t keep[2][0x10000];

static void fill_data(uint32_t seed)
{
    for (int p = 0; p < 2; p++)
        for (int i = 0; i < 0x10000; i++) {
            seed = seed * 1103515245u + 12345u;
            data[p][i] = (uint8_t)(seed >> 16);
        }
}

int main(void)
{
    /* strlen: 3 L + 5 instructions */
    const uint32_t strlen_w[9] = {
        I(0x20, 4, 6, 0),       /* lb a2,0(a0) */
        I(0x04, 6, 0, 5),       /* beq a2,zero,end */
        R(4, 0, 5, 0x25),       /* or a1,a0,zero */
        I(0x09, 4, 4, 1),       /* addiu a0,a0,1 */
        I(0x20, 4, 6, 0),       /* loop: lb a2,0(a0) */
        I(0x15, 6, 0, -2),      /* bnel a2,zero,loop */
        I(0x09, 4, 4, 1),       /* addiu a0,a0,1 */
        R(31, 0, 0, 0x08),      /* end: jr ra */
        R(4, 5, 2, 0x23),       /* subu v0,a0,a1 */
    };
    /* memcpy, a byte at a time forwards: 8 n + 8 instructions */
    const uint32_t memcpy_w[16] = {
        R(4, 0, 7, 0x25),       /* or a3,a0,zero */
        R(4, 0, 2, 0x25),       /* or v0,a0,zero */
        R(6, 0, 8, 0x25),       /* or t0,a2,zero */
        I(0x09, 6, 4, -1),      /* addiu a0,a2,-1 */
        I(0x04, 8, 0, 9),       /* beq t0,zero,end */
        R(4, 0, 6, 0x25),       /* or a2,a0,zero */
        I(0x20, 5, 8, 0),       /* loop: lb t0,0(a1) */
        I(0x09, 5, 5, 1),       /* addiu a1,a1,1 */
        I(0x28, 7, 8, 0),       /* sb t0,0(a3) */
        R(4, 0, 8, 0x25),       /* or t0,a0,zero */
        I(0x09, 6, 4, -1),      /* addiu a0,a2,-1 */
        I(0x09, 7, 7, 1),       /* addiu a3,a3,1 */
        I(0x05, 8, 0, -7),      /* bne t0,zero,loop */
        R(4, 0, 6, 0x25),       /* or a2,a0,zero */
        R(31, 0, 0, 0x08),      /* end: jr ra */
        0,                      /* nop */
    };
    uint32_t param = 0, off = 0;
    put_words(STRLEN_AT, strlen_w, 9);
    put_words(MEMCPY_AT, memcpy_w, 16);
    CHECK(known_match(strlen_w, 9, &param) == KNOWN_STRLEN);
    CHECK(known_match(memcpy_w, 16, &param) == KNOWN_MEMCPY);
    CHECK(known_resume(KNOWN_MEMCPY, &off) == KNOWN_MEMCPY_LOOP && off == 0x18);
    CHECK(known_resume(KNOWN_STRLEN, &off) == KNOWN_NONE);

    /* strlen: empty, short, long, across the pages */
    {
        static const uint32_t at[] = {0, 1, 100, 0xFFF0, 0xFFFF};
        static const uint32_t len[] = {0, 1, 2, 7, 40, 300};
        for (size_t i = 0; i < sizeof at / sizeof at[0]; i++)
            for (size_t k = 0; k < sizeof len / sizeof len[0]; k++) {
                uint32_t s = DATA + at[i];
                fill_data((uint32_t)(i * 31 + k));
                for (uint32_t b = 0; b < len[k]; b++) {
                    uint32_t o = at[i] + b;
                    if (!data[o >> 16][o & 0xFFFF]) data[o >> 16][o & 0xFFFF] = 'x';
                }
                data[(at[i] + len[k]) >> 16][(at[i] + len[k]) & 0xFFFF] = 0;
                start(STRLEN_AT, s, 0, 0);
                CHECK(known_run(&ca, KNOWN_STRLEN, 0));
                interp(&cb, 0);
                CHECK(same(&ca, &cb, "strlen", len[k]));
                CHECK(ca.r[2] == len[k]);
            }
    }

    /* memcpy, whole: sizes, page crossings, overlapping (forwards, as the game's loop copies) */
    {
        static const struct { uint32_t dst, src, n; } t[] = {
            {0x100, 0x2000, 0}, {0x100, 0x2000, 1}, {0x101, 0x2003, 7}, {0x8000, 0x200, 300},
            {0xFFF0, 0x100, 64}, {0x100, 0xFFE0, 100}, {0x1001, 0x1000, 50}, {0x1000, 0x1001, 50},
            {0x4000, 0x4000, 20}, {0x3000, 0x5000, 5000},
        };
        for (size_t i = 0; i < sizeof t / sizeof t[0]; i++) {
            fill_data((uint32_t)i + 100);
            start(MEMCPY_AT, DATA + t[i].dst, DATA + t[i].src, t[i].n);
            interp(&cb, 0);
            memcpy(keep, data, sizeof data);
            fill_data((uint32_t)i + 100);
            CHECK(known_run(&ca, KNOWN_MEMCPY, 0));
            CHECK(same(&ca, &cb, "memcpy", t[i].n));
            CHECK(memcmp(keep, data, sizeof data) == 0);
        }
    }

    /* memcpy in time slices of many sizes: each stop is where the interpreter is after as many
       instructions, at a block's start, and the copy ends as one whole run would */
    {
        static const uint32_t slice[] = {5, 6, 7, 8, 13, 14, 15, 21, 22, 23, 100, 1000};
        static const uint32_t sizes[] = {0, 1, 2, 3, 40, 129};
        for (size_t si = 0; si < sizeof slice / sizeof slice[0]; si++)
            for (size_t ni = 0; ni < sizeof sizes / sizeof sizes[0]; ni++) {
                uint32_t n = sizes[ni];
                int turns = 0;
                fill_data((uint32_t)(si * 7 + ni));
                start(MEMCPY_AT, DATA + 0x8000, DATA + 0x100, n);
                interp(&cb, 0);
                memcpy(keep, data, sizeof data);
                fill_data((uint32_t)(si * 7 + ni));
                while (ca.pc != RET && turns++ < 100000) {
                    alg_cpu before = ca;
                    uint64_t used;
                    bool ran;
                    ca.step_end = ca.steps + slice[si];
                    ran = ca.pc == MEMCPY_AT ? known_run(&ca, KNOWN_MEMCPY, 0)
                        : ca.pc == MEMCPY_AT + 0x18u ? known_run(&ca, KNOWN_MEMCPY_LOOP, 0) : false;
                    used = ca.steps - before.steps;
                    if (!ran) {
                        /* nothing fits (or the return): the interpreter takes the next block */
                        uint32_t block = ca.pc == MEMCPY_AT ? 6 : ca.pc == MEMCPY_AT + 0x18u ? 8 : 2;
                        CHECK(ca.pc == before.pc && ca.steps == before.steps);
                        CHECK(block > slice[si] || ca.pc == MEMCPY_AT + 0x38u);
                        interp(&ca, block);
                        continue;
                    }
                    CHECK(used <= slice[si]);
                    CHECK(ca.pc == RET || ca.pc == MEMCPY_AT + 0x18u || ca.pc == MEMCPY_AT + 0x38u);
                    CHECK(ca.pc == RET || slice[si] - used < (ca.pc == MEMCPY_AT + 0x38u ? 2u : 8u));
                }
                CHECK(same(&ca, &cb, "memcpy in slices", n));
                CHECK(memcmp(keep, data, sizeof data) == 0);
            }
    }

    /* each stop against the interpreter after as many instructions */
    {
        static const uint32_t slice[] = {6, 7, 13, 14, 15, 22, 30, 57};
        for (size_t si = 0; si < sizeof slice / sizeof slice[0]; si++) {
            fill_data(500 + (uint32_t)si);
            start(MEMCPY_AT, DATA + 0x8000, DATA + 0x100, 9);
            ca.step_end = slice[si];
            CHECK(known_run(&ca, KNOWN_MEMCPY, 0));
            memcpy(keep, data, sizeof data);
            fill_data(500 + (uint32_t)si);
            interp(&cb, ca.steps);
            CHECK(same(&ca, &cb, "memcpy stop", slice[si]));
            CHECK(memcmp(keep, data, sizeof data) == 0);
        }
    }

    /* nothing is run when the memory isn't there */
    start(STRLEN_AT, 0x0A000000u, 0, 0);
    CHECK(!known_run(&ca, KNOWN_STRLEN, 0) && ca.pc == STRLEN_AT && ca.steps == 0);
    start(MEMCPY_AT, DATA + 0xFF00, 0x0A000000u, 16);
    CHECK(!known_run(&ca, KNOWN_MEMCPY, 0) && ca.pc == MEMCPY_AT && ca.steps == 0);
    TEST_DONE();
}
