/* The recompiler against the interpreter. Random programs (ALU, loads and stores, branches of
   every kind with their delay slots, calls and returns, FPU, VFPU moves, traps, syscalls,
   unknown words, branches in delay slots) are generated as C, built by the real rw-tcc and
   loaded; each then runs from the same random state through the interpreter alone and through
   the native code, in random time slices, and every register, the step count, why and where it
   stopped and the data memory must match after every slice. No game data.
   RW_TEST_SEED=n picks another set of programs. */
#include "test.h"

#include "core/fs.h"
#include "cpu/allegrex.h"
#include "cpu/allegrex_ops.h"
#include "recomp/codegen.h"
#include "recomp/recomp.h"
#include "recomp/tcc_build.h"

#include <stdint.h>

#define CODE 0x08800000u
#define DATA 0x08900000u
#define PROGS 600
#define LEN 64              /* instructions per program */
#define STRIDE (LEN * 4)
#define CODE_SIZE (PROGS * STRIDE)
#define CODE_PAGES ((CODE_SIZE + 0xFFFF) / 0x10000)
#define RUNS 6              /* random starting states per program */
#define MAX_STEPS 4000
#ifdef _WIN32
#define RW_TEST_LIB_EXT ".dll"
#else
#define RW_TEST_LIB_EXT ".so"
#endif

static uint64_t rng = 0x9E3779B97F4A7C15ull;
static uint32_t rnd(void)
{
    rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
    return (uint32_t)(rng >> 16);
}
static uint32_t pick(uint32_t n) { return rnd() % n; }

static uint32_t I(uint32_t op, uint32_t rs, uint32_t rt, uint32_t imm) { return op << 26 | rs << 21 | rt << 16 | (imm & 0xFFFFu); }
static uint32_t R(uint32_t rs, uint32_t rt, uint32_t rd, uint32_t sa, uint32_t f) { return rs << 21 | rt << 16 | rd << 11 | sa << 6 | f; }

/* registers the programs write: s0 and s1 (16, 17) stay data pointers, ra mostly a return address */
static uint32_t wreg(void)
{
    uint32_t r = pick(32);
    if ((r == 16 || r == 17 || r == 31) && pick(16)) r = 1 + pick(15);
    return r;
}
static uint32_t anyreg(void) { return pick(32); }

/* a branch offset to somewhere in program start..start+LEN, from the instruction at a */
static uint32_t boff(uint32_t start, uint32_t a)
{
    uint32_t t = start + 4 * pick(LEN);
    return ((t - (a + 4)) >> 2) & 0xFFFFu;
}

static uint32_t gen(uint32_t start, uint32_t a)
{
    static const uint32_t special[] = {0x00, 0x02, 0x03, 0x04, 0x06, 0x07, 0x0A, 0x0B, 0x0F, 0x10, 0x11, 0x12, 0x13,
        0x16, 0x17, 0x18, 0x19, 0x1A, 0x1B, 0x1C, 0x1D, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x2A, 0x2B,
        0x2C, 0x2D, 0x2E, 0x2F};
    static const uint32_t traps[] = {0x30, 0x31, 0x32, 0x33, 0x34, 0x36};
    static const uint32_t loads[] = {0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x30, 0x31};
    static const uint32_t stores[] = {0x28, 0x29, 0x2A, 0x2B, 0x2E, 0x38, 0x39};
    static const uint32_t fpu_s[] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x0C, 0x0D, 0x0E, 0x0F, 0x24,
        0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3A, 0x3B, 0x3C, 0x3D, 0x3E, 0x3F};
    uint32_t k = pick(1000);
    if (k < 260) {   /* special ALU */
        uint32_t f = special[pick(sizeof special / 4)], sa = pick(32);
        uint32_t rs = anyreg();
        if (f == 0x02 && pick(2)) rs = 1;                      /* rotr */
        if (f == 0x06 && pick(2)) sa = 1; else if (f == 0x06) sa = 0;
        if (f != 0x00 && f != 0x02 && f != 0x03 && f != 0x06) sa = (f == 0x06) ? sa : 0;
        if (f == 0x02) rs &= 1;
        return R(rs, anyreg(), wreg(), sa, f);
    }
    if (k < 420) {   /* immediate ALU */
        uint32_t op = 0x08 + pick(8);
        uint32_t imm = pick(4) ? pick(0x10000) : (uint32_t)(int32_t)(int16_t)(pick(64) - 32);
        if (op == 0x0F && pick(3) == 0) imm = 0x7FFF;
        return I(op, anyreg(), wreg(), imm);
    }
    if (k < 540) {   /* loads */
        uint32_t base = pick(10) ? 16 + pick(2) : anyreg();
        if (base == 31) base = 16;
        return I(loads[pick(sizeof loads / 4)], base, wreg(), (uint32_t)(int32_t)(pick(256) - 128));
    }
    if (k < 640) {   /* stores: only through the data pointers, so the code is never written */
        return I(stores[pick(sizeof stores / 4)], 16 + pick(2), anyreg(), (uint32_t)(int32_t)(pick(256) - 128));
    }
    if (k < 760) {   /* conditional branches */
        uint32_t w = pick(6);
        if (w < 3) {
            static const uint32_t ops[] = {0x04, 0x05, 0x06, 0x07, 0x14, 0x15, 0x16, 0x17};
            return I(ops[pick(8)], anyreg(), pick(3) ? anyreg() : 0, boff(start, a));
        }
        if (w == 3) {
            static const uint32_t rt[] = {0x00, 0x01, 0x02, 0x03, 0x10, 0x11, 0x12, 0x13};
            return I(0x01, anyreg(), rt[pick(8)], boff(start, a));
        }
        if (w == 4) return I(0x11, 0x08, pick(4), boff(start, a));                          /* bc1f/t(l) */
        return I(0x12, 0x08, pick(32) << 2 | pick(4), boff(start, a));                      /* bvf/bvt(l) */
    }
    if (k < 800) {   /* jumps */
        uint32_t w = pick(6);
        if (w == 0) return 0x08000000u | (((start + 4 * pick(LEN)) >> 2) & 0x03FFFFFFu);   /* j */
        if (w <= 2) return 0x0C000000u | (((CODE + STRIDE * pick(PROGS)) >> 2) & 0x03FFFFFFu);   /* jal another program */
        if (w == 3) return R(31, 0, 0, 0, 0x08);                                            /* jr ra */
        if (w == 4) return R(pick(4) ? 31 : anyreg(), 0, 0, 0, 0x08);
        return R(pick(2) ? 18 : anyreg(), 0, pick(2) ? 31 : wreg(), 0, 0x09);              /* jalr (s2 often a program) */
    }
    if (k < 900) {   /* FPU */
        uint32_t w = pick(10);
        if (w < 6) return 0x11u << 26 | 0x10u << 21 | pick(32) << 16 | pick(32) << 11 | pick(32) << 6 | fpu_s[pick(sizeof fpu_s / 4)];
        if (w == 6) return 0x11u << 26 | 0x14u << 21 | pick(32) << 11 | pick(32) << 6 | 0x20;   /* cvt.s.w */
        if (w == 7) return 0x11u << 26 | 0x00u << 21 | wreg() << 16 | pick(32) << 11;           /* mfc1 */
        if (w == 8) return 0x11u << 26 | 0x04u << 21 | anyreg() << 16 | pick(32) << 11;         /* mtc1 */
        return 0x11u << 26 | (pick(2) ? 0x02u : 0x06u) << 21 | (pick(2) ? wreg() : anyreg()) << 16 | (pick(2) ? 31u : pick(32)) << 11;   /* cfc1 / ctc1 */
    }
    if (k < 950) {   /* Allegrex additions */
        uint32_t w = pick(5);
        if (w == 0) { uint32_t pos = pick(32); return 0x1Fu << 26 | anyreg() << 21 | wreg() << 16 | pick(32 - pos) << 11 | pos << 6 | 0x00; }   /* ext */
        if (w == 1) { uint32_t pos = pick(32); return 0x1Fu << 26 | anyreg() << 21 | wreg() << 16 | (pick(8) ? pos + pick(32 - pos) : pick(32)) << 11 | pos << 6 | 0x04; }   /* ins */
        if (w == 2) { static const uint32_t sa[] = {0x02, 0x03, 0x10, 0x14, 0x18, 0x05}; return 0x1Fu << 26 | anyreg() << 16 | wreg() << 11 | sa[pick(6)] << 6 | 0x20; }
        if (w == 3) return 0x1Cu << 26 | (pick(2) ? wreg() : anyreg()) << 16 | (pick(2) ? 0x24u : 0x26u);   /* mfic / mtic */
        return 0x12u << 26 | (pick(2) ? 3u : 7u) << 21 | (pick(2) ? wreg() : anyreg()) << 16 | pick(128);   /* mfv / mtv */
    }
    if (k < 965) return R(anyreg(), anyreg(), 0, 0, traps[pick(6)]) | pick(1024) << 6;
    if (k < 975) return pick(0x100000) << 6 | 0x0C;   /* syscall */
    if (k < 980) return pick(0x100000) << 6 | 0x0D;   /* break */
    if (k < 990) {   /* VFPU arithmetic and loads/stores: called in place by the generated code */
        static const uint32_t ops[] = {0x18, 0x19, 0x1B, 0x34, 0x37, 0x3C, 0x3F, 0x36, 0x35};
        return ops[pick(9)] << 26 | (rnd() & 0x03FFFFFFu);
    }
    if (k < 995) return 0x2Fu << 26 | rnd() >> 6;     /* cache */
    return (pick(2) ? 0x13u : 0x3Bu) << 26 | (rnd() & 0x03FFFFFFu);   /* unknown */
}

static uint8_t code[CODE_PAGES][0x10000];
static uint8_t data0[0x10000];

typedef struct {
    alg_cpu own;
    alg_cpu *c;   /* own, or the module's CPU once loaded */
    uint8_t code[CODE_PAGES][0x10000];
    uint8_t data[0x10000];
} machine;
static machine ma, mb;

static void map(machine *m)
{
    memset(m->c->page, 0, sizeof m->c->page);
    for (int p = 0; p < CODE_PAGES; p++) m->c->page[((CODE & 0x1FFFFFFFu) >> ALG_PAGE_BITS) + p] = m->code[p];
    m->c->page[(DATA & 0x1FFFFFFFu) >> ALG_PAGE_BITS] = m->data;
}

static float rnd_float(void)
{
    static const float nice[] = {0.0f, -0.0f, 1.0f, -1.0f, 0.5f, 2.5f, 3.5f, -2.5f, 1e10f, -1e10f, 3e9f, 2147483520.0f, 1e-40f};
    uint32_t w = pick(4);
    float f;
    if (w == 0) return nice[pick(sizeof nice / sizeof nice[0])];
    if (w == 1) { uint32_t u = rnd(); memcpy(&f, &u, 4); return f; }   /* any bits: NaNs, denormals */
    return (float)((int32_t)rnd() >> pick(24)) / (float)(1 + pick(1000));
}

static void start_state(alg_cpu *c, uint32_t pc)
{
    alg_reset(c, pc);
    for (int r = 1; r < 32; r++) c->r[r] = pick(3) ? rnd() : pick(4) ? pick(16) : (uint32_t)-(int32_t)pick(16);
    c->r[16] = DATA + 0x100 + (pick(0xFD00) & ~(pick(4) ? 3u : 0u));
    c->r[17] = DATA + 0x8000 + (pick(0x7E00) & ~3u);
    c->r[18] = CODE + STRIDE * pick(PROGS);
    c->r[31] = CODE + STRIDE * pick(PROGS);
    c->hi = rnd();
    c->lo = rnd();
    for (int r = 0; r < 32; r++) c->fpr.f[r] = rnd_float();
    c->fcr31 = pick(4) | (pick(2) << 23);
    for (int r = 0; r < 128; r++) c->v[r] = rnd_float();
    c->vctl[3] = rnd() & 0x3F;
}

static int diffs;

static void compare(const machine *a, const machine *b, int prog, int run, int slice)
{
    const alg_cpu *x = a->c, *y = b->c;
    char what[256] = "";
    if (memcmp(x->r, y->r, sizeof x->r)) {
        for (int r = 0; r < 32; r++)
            if (x->r[r] != y->r[r]) { snprintf(what, sizeof what, "r%d %08X vs %08X", r, x->r[r], y->r[r]); break; }
    } else if (x->pc != y->pc || x->npc != y->npc) snprintf(what, sizeof what, "pc %08X/%08X vs %08X/%08X", x->pc, x->npc, y->pc, y->npc);
    else if (x->steps != y->steps) snprintf(what, sizeof what, "steps %llu vs %llu", (unsigned long long)x->steps, (unsigned long long)y->steps);
    else if (x->stop != y->stop || x->stop_arg != y->stop_arg) snprintf(what, sizeof what, "stop %d/%08X vs %d/%08X", x->stop, x->stop_arg, y->stop, y->stop_arg);
    else if (x->stop != ALG_STOP_STEPS && x->stop_pc != y->stop_pc) snprintf(what, sizeof what, "stop_pc %08X vs %08X", x->stop_pc, y->stop_pc);
    else if (x->hi != y->hi || x->lo != y->lo) snprintf(what, sizeof what, "hi/lo");
    else if (memcmp(&x->fpr, &y->fpr, sizeof x->fpr)) {
        for (int r = 0; r < 32; r++)
            if (x->fpr.u[r] != y->fpr.u[r]) { snprintf(what, sizeof what, "f%d %08X vs %08X", r, x->fpr.u[r], y->fpr.u[r]); break; }
    } else if (x->fcr31 != y->fcr31) snprintf(what, sizeof what, "fcr31 %08X vs %08X", x->fcr31, y->fcr31);
    else if (x->ic != y->ic) snprintf(what, sizeof what, "ic");
    else if (memcmp(x->v, y->v, sizeof x->v) || memcmp(x->vctl, y->vctl, sizeof x->vctl)) {
        snprintf(what, sizeof what, "VFPU control");
        for (int k = 0; k < 128; k++)
            if (memcmp(&x->v[k], &y->v[k], sizeof x->v[k])) {
                uint32_t u, w;
                memcpy(&u, &x->v[k], 4);
                memcpy(&w, &y->v[k], 4);
                snprintf(what, sizeof what, "VFPU v[%d] %08X vs %08X", k, u, w);
                break;
            }
    }
    else if (memcmp(a->data, b->data, sizeof a->data)) snprintf(what, sizeof what, "data memory");
    if (!what[0]) return;
    if (diffs++ < 20) {
        fprintf(stderr, "program %d (0x%08X) run %d slice %d: %s (stop %s, step %llu)\n", prog, CODE + (uint32_t)prog * STRIDE,
                run, slice, what, alg_stop_name(x->stop), (unsigned long long)x->steps);
    }
}

int main(void)
{
    static uint32_t entries[PROGS];
    char dir[RW_PATH_MAX], src[RW_PATH_MAX], lib[RW_PATH_MAX], log[RW_PATH_MAX], msg[512], **files = NULL;
    int nfiles = 0;
    cg_module m;
    cg_stats st;
    uint64_t total = 0, native = 0, single = 0;

    if (getenv("RW_TEST_SEED")) rng ^= strtoull(getenv("RW_TEST_SEED"), NULL, 10) * 0x2545F4914F6CDD1Dull;
    setvbuf(stdout, NULL, _IONBF, 0);
    for (int p = 0; p < PROGS; p++) {
        uint32_t start = CODE + (uint32_t)p * STRIDE;
        entries[p] = start;
        for (uint32_t i = 0; i < LEN; i++) {
            uint32_t a = start + 4 * i, w = i >= LEN - 2 ? 0x0000000Du : gen(start, a), off = a - CODE;
            code[off >> 16][off & 0xFFFF] = (uint8_t)w;
            code[off >> 16][(off & 0xFFFF) + 1] = (uint8_t)(w >> 8);
            code[off >> 16][(off & 0xFFFF) + 2] = (uint8_t)(w >> 16);
            code[off >> 16][(off & 0xFFFF) + 3] = (uint8_t)(w >> 24);
        }
    }
    for (int k = 0; k < 0x10000; k++) data0[k] = (uint8_t)rnd();
    ma.c = &ma.own;
    mb.c = &mb.own;
    memcpy(ma.code, code, sizeof code);
    map(&ma);

    /* generate, build with rw-tcc, load */
    memset(&m, 0, sizeof m);
    m.build_id = "test";
    m.text = CODE;
    m.text_size = CODE_SIZE;
    m.entries = entries;
    m.nentries = PROGS;
    if (!fs_exe_dir(dir) || !fs_join(src, dir, "recomp_test") || !fs_join(lib, src, "test" RW_TEST_LIB_EXT) ||
        !fs_join(log, src, "build.log")) return 1;
    fs_remove(lib);
    if (!cg_generate(ma.c, &m, src, &files, &nfiles, &st, msg, sizeof msg)) {
        fprintf(stderr, "generate: %s\n", msg);
        return 1;
    }
    printf("generated %d functions, %llu instructions (%llu as C), %llu entry points\n", st.functions,
           (unsigned long long)st.instructions, (unsigned long long)st.native, (unsigned long long)st.entries);
    if (!tcc_build_module((const char *const *)files, nfiles, lib, src, log, msg, sizeof msg)) {
        fprintf(stderr, "build: %s (see %s)\n", msg, log);
        return 1;
    }
    for (int k = 0; k < nfiles; k++) free(files[k]);
    free(files);

    for (int p = 0; p < PROGS; p++) {
        for (int run = 0; run < RUNS; run++) {
            uint64_t seed = rng;
            memcpy(ma.code, code, sizeof code);
            memcpy(mb.code, code, sizeof code);
            memcpy(ma.data, data0, sizeof data0);
            memcpy(mb.data, data0, sizeof data0);
            map(&ma);
            map(&mb);
            start_state(ma.c, entries[p]);
            rng = seed;
            start_state(mb.c, entries[p]);
            if (!mb.c->native && !recomp_load_file(&mb.c, lib, "test", CODE, CODE_SIZE, msg, sizeof msg)) {
                fprintf(stderr, "load: %s\n", msg);
                return 1;
            }
            mb.c->native_steps = mb.c->single_steps = 0;
            for (int slice = 0; slice < 200; slice++) {
                uint64_t n = pick(8) ? 1 + pick(400) : 1 + pick(8);
                alg_run(ma.c, n);
                alg_run(mb.c, n);
                compare(&ma, &mb, p, run, slice);
                if (diffs || ma.c->steps >= MAX_STEPS) break;
                if (ma.c->stop != ALG_STOP_STEPS && ma.c->stop != ALG_STOP_SYSCALL) break;
                ma.c->stop = mb.c->stop = ALG_RUNNING;
            }
            total += mb.c->steps;
            native += mb.c->native_steps - mb.c->single_steps;
            single += mb.c->single_steps;
            if (diffs) break;
        }
        if (diffs) break;
    }
    printf("%llu instructions compared, %.1f%% ran natively (%llu handed to the interpreter), %d differences\n",
           (unsigned long long)total, total ? 100.0 * (double)native / (double)total : 0.0, (unsigned long long)single, diffs);
    CHECK(diffs == 0);
    CHECK(native > total / 2);
    recomp_unload(mb.c);
    TEST_DONE();
}
