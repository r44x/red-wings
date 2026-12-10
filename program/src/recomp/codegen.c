/* The Allegrex recompiler: analysis and C generation (see codegen.h and DESIGN.md, "The recompiler").

   Analysis: recursive descent from the known entries; every jal / bal / jalr target becomes a
   function, every branch target and every return point (after a call, after a syscall) a block
   start. Pointers into the code found in the module's data, and lui/addiu (lui/ori) pairs that
   build an address in the code, become functions too when what they point at decodes as code.
   A function ends where it runs into another function's entry.

   Generated code: one C function per guest function, entered at any block start through a
   switch on c->pc (alg_run enters it only with npc = pc + 4). Every block checks the step budget
   first and doesn't start if it doesn't fit, so time slices end exactly where the interpreter's
   do; steps are added a block at a time and taken back for the instructions not done when an
   instruction stops. A branch evaluates its condition, runs its delay slot (skipped by a likely
   branch not taken), then jumps: local targets are gotos, calls are nested C calls through the
   native table (the caller goes on natively only if the callee came back to the return point;
   jal and bal call the target's function by name), a jump through a register other than ra (jump
   tables, tail calls) goes on in this function or, nested, in the target's, and everything else
   goes back to alg_run with pc and npc set. VFPU operations call its semantics
   (cpu/vfpu.c, through rt->vfpu) in place, as the interpreter does; one that stops (an unknown
   encoding, a fault) leaves the state a stopped instruction leaves. Instructions with no C form
   here are handed to the interpreter one at a time (rt->step), counted in single_steps. */
#include "recomp/codegen.h"

#include "cpu/allegrex_ops.h"   /* alg_vidx: VFPU lanes are worked out when the C is written */
#include "recomp/known.h"

#include "core/fs.h"
#include "core/log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_FN_INSNS 262144u
#define PLAUSIBLE_INSNS 4096u
#define CALL_DEPTH 200

#define RS(i) (((i) >> 21) & 31)
#define RT(i) (((i) >> 16) & 31)
#define RD(i) (((i) >> 11) & 31)
#define SA(i) (((i) >> 6) & 31)
#define FUNCT(i) ((i) & 63)
#define IMM(i) ((uint32_t)(int32_t)(int16_t)((i) & 0xFFFF))
#define IMMU(i) ((i) & 0xFFFFu)

/* ---- decoding: what kind of instruction (mirrors the interpreter's decoder) ---- */

enum { K_PLAIN, K_EXEC, K_UNKNOWN, K_BRANCH, K_JUMP, K_JUMPREG, K_SYSCALL, K_BREAK };

typedef struct {
    int kind;
    bool likely, link;          /* link: a call (jal, bal, bltzal..., jalr) */
    uint32_t target;            /* K_BRANCH, K_JUMP */
} dec;

static bool is_control(int k) { return k == K_BRANCH || k == K_JUMP || k == K_JUMPREG; }

static dec decode(uint32_t inst, uint32_t a)
{
    dec d = {K_PLAIN, false, false, 0};
    uint32_t op = inst >> 26, btarget = a + 4 + (IMM(inst) << 2);
    switch (op) {
    case 0x00:
        switch (FUNCT(inst)) {
        case 0x08: d.kind = K_JUMPREG; break;
        case 0x09: d.kind = K_JUMPREG; d.link = true; break;
        case 0x0C: d.kind = K_SYSCALL; break;
        case 0x0D: d.kind = K_BREAK; break;
        case 0x00: case 0x02: case 0x03: case 0x04: case 0x06: case 0x07: case 0x0A: case 0x0B: case 0x0F:
        case 0x10: case 0x11: case 0x12: case 0x13: case 0x16: case 0x17: case 0x18: case 0x19: case 0x1A:
        case 0x1B: case 0x1C: case 0x1D: case 0x20: case 0x21: case 0x22: case 0x23: case 0x24: case 0x25:
        case 0x26: case 0x27: case 0x2A: case 0x2B: case 0x2C: case 0x2D: case 0x2E: case 0x2F: case 0x30:
        case 0x31: case 0x32: case 0x33: case 0x34: case 0x36:
            break;
        default: d.kind = K_UNKNOWN; break;
        }
        break;
    case 0x01:
        switch (RT(inst)) {
        case 0x00: case 0x01: case 0x02: case 0x03: case 0x10: case 0x11: case 0x12: case 0x13:
            d.kind = K_BRANCH;
            d.likely = (RT(inst) & 2) != 0;
            d.link = (RT(inst) & 0x10) != 0;
            d.target = btarget;
            break;
        default: d.kind = K_UNKNOWN; break;
        }
        break;
    case 0x02: case 0x03:
        d.kind = K_JUMP;
        d.link = op == 3;
        d.target = ((a + 4) & 0xF0000000u) | (inst & 0x03FFFFFFu) << 2;
        break;
    case 0x04: case 0x05: case 0x06: case 0x07: case 0x14: case 0x15: case 0x16: case 0x17:
        d.kind = K_BRANCH;
        d.likely = op >= 0x14;
        d.target = btarget;
        break;
    case 0x08: case 0x09: case 0x0A: case 0x0B: case 0x0C: case 0x0D: case 0x0E: case 0x0F:
        break;
    case 0x11:
        switch (RS(inst)) {
        case 0x00: case 0x02: case 0x04: case 0x06: break;
        case 0x08:
            if (RT(inst) > 3) d.kind = K_UNKNOWN;
            else { d.kind = K_BRANCH; d.likely = (RT(inst) & 2) != 0; d.target = btarget; }
            break;
        case 0x10: {
            uint32_t f = FUNCT(inst);
            if (!(f <= 0x07 || (f >= 0x0C && f <= 0x0F) || f == 0x24 || f >= 0x30)) d.kind = K_UNKNOWN;
            break;
        }
        case 0x14: if (FUNCT(inst) != 0x20) d.kind = K_UNKNOWN; break;
        default: d.kind = K_UNKNOWN; break;
        }
        break;
    case 0x12:
        if (RS(inst) == 8) { d.kind = K_BRANCH; d.likely = (inst >> 17) & 1; d.target = btarget; }
        else d.kind = K_EXEC;   /* mfv/mtv/mfvc/mtvc, or a stop the interpreter makes */
        break;
    case 0x1C:
        if (FUNCT(inst) != 0x24 && FUNCT(inst) != 0x26) d.kind = K_UNKNOWN;
        break;
    case 0x1F:
        switch (FUNCT(inst)) {
        case 0x00: break;
        case 0x04: if (RD(inst) < SA(inst)) d.kind = K_UNKNOWN; break;
        case 0x20:
            switch (SA(inst)) {
            case 0x02: case 0x03: case 0x10: case 0x14: case 0x18: break;
            default: d.kind = K_UNKNOWN; break;
            }
            break;
        default: d.kind = K_UNKNOWN; break;
        }
        break;
    case 0x20: case 0x21: case 0x22: case 0x23: case 0x24: case 0x25: case 0x26: case 0x28: case 0x29:
    case 0x2A: case 0x2B: case 0x2E: case 0x2F: case 0x30: case 0x31: case 0x38: case 0x39:
        break;
    case 0x18: case 0x19: case 0x1B: case 0x32: case 0x34: case 0x35: case 0x36:
    case 0x37: case 0x3A: case 0x3C: case 0x3D: case 0x3E: case 0x3F:
        d.kind = K_EXEC;   /* VFPU */
        break;
    default: d.kind = K_UNKNOWN; break;
    }
    return d;
}

/* ---- analysis ---- */

typedef struct { uint32_t *v; size_t n, cap; } u32s;

static bool push(u32s *l, uint32_t v)
{
    if (l->n == l->cap) {
        size_t cap = l->cap ? l->cap * 2 : 256;
        uint32_t *p = realloc(l->v, cap * sizeof *p);
        if (!p) return false;
        l->v = p;
        l->cap = cap;
    }
    l->v[l->n++] = v;
    return true;
}

typedef struct {
    const alg_cpu *c;
    const cg_module *m;
    uint32_t words;
    uint8_t *entry;             /* per word: a function starts here */
    uint8_t *cand;              /* per word: already a pointer candidate */
    u32s *visit;                /* when set, explore lists every word it reaches */
    uint32_t *blk, *seen;       /* per word: the stamp of the exploration that made it a block start / reached it */
    uint32_t stamp;
    bool final;                 /* the current exploration stops at other functions' entries */
    uint32_t cur;               /* its entry */
    u32s blocks;               /* the current exploration's block starts */
    u32s stack;
} cg;

static bool in_text(const cg *g, uint32_t a) { return !(a & 3) && a - g->m->text < g->m->text_size; }
static uint32_t widx(const cg *g, uint32_t a) { return (a - g->m->text) >> 2; }

static bool fetch(const alg_cpu *c, uint32_t a, uint32_t *w)
{
    uint32_t m = a & 0x1FFFFFFFu;
    const uint8_t *p = c->page[m >> ALG_PAGE_BITS];
    if (!p || (a & 3)) return false;
    p += m & 0xFFFFu;
    *w = (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
    return true;
}

static void add_block(cg *g, uint32_t t)
{
    if (!in_text(g, t) || g->blk[widx(g, t)] == g->stamp) return;
    if (g->final && t != g->cur && g->entry[widx(g, t)]) return;   /* another function's: left through alg_run */
    g->blk[widx(g, t)] = g->stamp;
    push(&g->blocks, t);
    push(&g->stack, t);
}

typedef struct { bool unknown, returns; uint32_t count; } explored;

/* Explores from entry. final: stop at other functions' entries (the last pass, for generating).
   calls / ptrs (may be NULL) collect call targets and lui/addiu addresses. */
static explored explore(cg *g, uint32_t entry, bool final, u32s *calls, u32s *ptrs, uint32_t limit)
{
    explored r = {false, false, 0};
    g->stamp++;
    g->final = final;
    g->cur = entry;
    g->blocks.n = g->stack.n = 0;
    add_block(g, entry);
    while (g->stack.n && r.count < limit) {
        uint32_t s = g->stack.v[--g->stack.n], a = s, hi[32];
        uint32_t hi_ok = 0;
        for (;;) {
            uint32_t w;
            dec d;
            if (!in_text(g, a)) break;
            if (a != s && (g->blk[widx(g, a)] == g->stamp || g->seen[widx(g, a)] == g->stamp)) break;
            if (final && a != entry && g->entry[widx(g, a)]) break;
            if (!fetch(g->c, a, &w)) { r.unknown = true; break; }
            g->seen[widx(g, a)] = g->stamp;
            if (g->visit) push(g->visit, a);
            if (++r.count >= limit) break;
            d = decode(w, a);
            if (ptrs) {   /* addresses built in two halves */
                uint32_t op = w >> 26;
                if (op == 0x0F) { hi[RT(w)] = IMMU(w) << 16; hi_ok |= 1u << RT(w); }
                else if ((op == 0x09 || op == 0x0D) && (hi_ok >> RS(w) & 1)) {
                    uint32_t v = hi[RS(w)] + (op == 0x09 ? IMM(w) : IMMU(w));
                    if (in_text(g, v) && !g->cand[widx(g, v)]) { g->cand[widx(g, v)] = 1; push(ptrs, v); }
                }
            }
            if (d.kind == K_PLAIN || d.kind == K_EXEC) { a += 4; continue; }
            if (d.kind == K_UNKNOWN) { r.unknown = true; break; }
            if (d.kind == K_SYSCALL) { add_block(g, a + 4); break; }
            if (d.kind == K_BREAK) break;
            /* a branch or jump: its delay slot, then where it goes */
            r.returns = true;
            if (in_text(g, a + 4)) {
                g->seen[widx(g, a + 4)] = g->stamp;
                if (g->visit) push(g->visit, a + 4);
            }
            {
                uint32_t dw;
                if (!fetch(g->c, a + 4, &dw) || is_control(decode(dw, a + 4).kind)) break;   /* handed to the interpreter */
            }
            if (d.link) {
                if (d.kind != K_JUMPREG && calls) push(calls, d.target);
                add_block(g, a + 8);
            } else if (d.kind == K_BRANCH || d.kind == K_JUMP) {
                if (!(final && in_text(g, d.target) && d.target != entry && g->entry[widx(g, d.target)]))
                    add_block(g, d.target);
                if (d.kind == K_BRANCH) add_block(g, a + 8);
            }
            break;
        }
    }
    return r;
}

/* Does a pointer land on something that looks like a function? It must decode without an unknown
   instruction and reach a jump or return. */
static bool plausible(cg *g, uint32_t a)
{
    uint32_t w;
    explored r;
    if (!in_text(g, a) || !fetch(g->c, a, &w) || w == 0) return false;
    r = explore(g, a, false, NULL, NULL, PLAUSIBLE_INSNS);
    return !r.unknown && r.returns && r.count < PLAUSIBLE_INSNS;
}

/* ---- emitting C ---- */

typedef struct {
    FILE *f;
    cg *g;
    uint32_t entry;
    uint64_t insns, native;
    int known;            /* known routines found (recomp/known.h) */
} em;

static bool is_block(const em *e, uint32_t a)
{
    return in_text(e->g, a) && e->g->blk[widx(e->g, a)] == e->g->stamp;
}

/* Goes on at a constant address: a goto inside the function, else back to alg_run. */
static void transfer(em *e, uint32_t t)
{
    if (is_block(e, t)) fprintf(e->f, "goto L_%08X;", t);
    else fprintf(e->f, "{ c->pc = 0x%08Xu; c->npc = 0x%08Xu; return; }", t, t + 4);
}

/* An instruction that stopped: undone steps, the state the interpreter leaves. */
static void fault(em *e, uint32_t a, const char *npc, uint32_t ns)
{
    fprintf(e->f, "{ ex_ = 0x%08Xu; nx_ = %s; ns_ = %uu; goto fault_; }", a, npc, ns);
}

static void exec(em *e, uint32_t a, const char *npc, uint32_t ns, bool then_return)
{
    fprintf(e->f, "  c->steps -= %uu; c->pc = 0x%08Xu; c->npc = %s; c->single_steps++; rw_rt_g->step(c);", ns, a, npc);
    if (then_return) fprintf(e->f, " return;\n");
    else fprintf(e->f, " if (c->stop) return; c->steps += %uu;\n", ns - 1);
}

#define W(r) ((r) != 0)   /* writes to r0 are dropped */

/* The common VFPU operations written out as C (counts from the game: lv.q and sv.q are half of its VFPU
   work, then vscl, vmul, vdot, vadd, vsat0 ...). Lanes are worked out here; the operations are the
   ones cpu/vfpu.c does with no prefix pending, so the arithmetic runs inline only while vpfxs, vpfxt
   and vpfxd are at rest, and calls the VFPU's semantics otherwise. False: not one of them. */
static bool emit_vfpu(em *e, uint32_t inst, uint32_t a, const char *npc, uint32_t ns)
{
    FILE *f = e->f;
    uint32_t op = inst >> 26, sub = (inst >> 23) & 7, rs = RS(inst);
    int vd = (int)(inst & 0x7F), vs = (int)((inst >> 8) & 0x7F), vt = (int)((inst >> 16) & 0x7F);
    int n = 1 + (int)((inst >> 7) & 1) + 2 * (int)((inst >> 15) & 1), nd = n;
    char x[4][64];
    if (op == 0x32 || op == 0x3A || op == 0x36 || op == 0x3E) {
        fprintf(f, "  ea_ = R[%u] + 0x%08Xu; ", rs, (uint32_t)(int32_t)(int16_t)(inst & 0xFFFC));
        if (op == 0x32 || op == 0x3A) {
            int l = alg_vidx((int)(RT(inst) | (inst & 3) << 5), 1, 0);
            fprintf(f, "%s(c, ea_, %d); if (c->stop) ", op == 0x32 ? "alg_lvs" : "alg_svs", l);
        } else {
            int reg = (int)(RT(inst) | (inst & 1) << 5);
            fprintf(f, "%s(c, ea_, %d, %d, %d, %d); if (c->stop) ", op == 0x36 ? "alg_lvq" : "alg_svq",
                    alg_vidx(reg, 4, 0), alg_vidx(reg, 4, 1), alg_vidx(reg, 4, 2), alg_vidx(reg, 4, 3));
        }
        fault(e, a, npc, ns);
        fputc('\n', f);
        return true;
    }
    if (op == 0x18 && (sub == 0 || sub == 1 || sub == 7)) {   /* vadd vsub vdiv */
        const char *o = sub == 0 ? "+" : sub == 1 ? "-" : "/";
        for (int i = 0; i < n; i++)
            snprintf(x[i], sizeof x[i], "c->v[%d] %s c->v[%d]", alg_vidx(vs, n, i), o, alg_vidx(vt, n, i));
    } else if (op == 0x19 && (sub == 0 || sub == 2)) {         /* vmul vscl */
        for (int i = 0; i < n; i++)
            snprintf(x[i], sizeof x[i], "c->v[%d] * c->v[%d]", alg_vidx(vs, n, i), sub == 2 ? alg_vidx(vt, 1, 0) : alg_vidx(vt, n, i));
    } else if (op == 0x19 && sub == 1) {                       /* vdot: summed in lane order from +0 */
        fputs("  if (c->vctl[0] == 0xE4u && c->vctl[1] == 0xE4u && c->vctl[2] == 0u) { float d_ = 0.0f;", f);
        for (int i = 0; i < n; i++) fprintf(f, " d_ += c->v[%d] * c->v[%d];", alg_vidx(vs, n, i), alg_vidx(vt, n, i));
        fprintf(f, " c->v[%d] = d_; } else { rw_rt_g->vfpu(c, 0x%08Xu); if (c->stop) ", alg_vidx(vd, 1, 0), inst);
        fault(e, a, npc, ns);
        fputs(" }\n", f);
        return true;
    } else if (op == 0x34 && ((inst >> 21) & 31) == 0) {       /* vmov vabs vneg vsat0 vsat1 vzero vone */
        uint32_t u = (inst >> 16) & 31;
        if (u == 3 || u > 7) return false;
        for (int i = 0; i < n; i++) {
            int l = alg_vidx(vs, n, i);
            switch (u) {
            case 0: snprintf(x[i], sizeof x[i], "c->v[%d]", l); break;
            case 1: snprintf(x[i], sizeof x[i], "alg_vabs(c->v[%d])", l); break;
            case 2: snprintf(x[i], sizeof x[i], "-c->v[%d]", l); break;
            case 4: snprintf(x[i], sizeof x[i], "alg_vsat0(c->v[%d])", l); break;
            case 5: snprintf(x[i], sizeof x[i], "alg_vsat1(c->v[%d])", l); break;
            case 6: snprintf(x[i], sizeof x[i], "0.0f"); break;
            default: snprintf(x[i], sizeof x[i], "1.0f"); break;
            }
        }
    } else {
        return false;
    }
    /* every lane computed before any is written: d may be s or t */
    fputs("  if (c->vctl[0] == 0xE4u && c->vctl[1] == 0xE4u && c->vctl[2] == 0u) {", f);
    for (int i = 0; i < nd; i++) fprintf(f, " float d%d_ = %s;", i, x[i]);
    for (int i = 0; i < nd; i++) fprintf(f, " c->v[%d] = d%d_;", alg_vidx(vd, nd, i), i);
    fprintf(f, " } else { rw_rt_g->vfpu(c, 0x%08Xu); if (c->stop) ", inst);
    fault(e, a, npc, ns);
    fputs(" }\n", f);
    return true;
}

/* One instruction that isn't a branch. npc: what npc is while it runs ("0x...u" or an expression
   in a delay slot); ns: the steps to take back if it doesn't complete. */
static void emit_op(em *e, uint32_t inst, uint32_t a, const char *npc, uint32_t ns)
{
    FILE *f = e->f;
    uint32_t s = RS(inst), t = RT(inst), d = RD(inst), sa = SA(inst), op = inst >> 26;
    dec k = decode(inst, a);
    e->insns++;
    if (k.kind == K_EXEC && op == 0x12 && (s == 3 || s == 7)) {   /* mfv mfvc mtv mtvc: can't stop */
        fprintf(f, "  rw_rt_g->vfpu_move(c, 0x%08Xu);\n", inst);
        e->native++;
        return;
    }
    if (k.kind == K_EXEC && op != 0x12 && emit_vfpu(e, inst, a, npc, ns)) {
        e->native++;
        return;
    }
    if (k.kind == K_EXEC && op != 0x12) {   /* the rest of the VFPU */
        fprintf(f, "  rw_rt_g->vfpu(c, 0x%08Xu); if (c->stop) ", inst);
        fault(e, a, npc, ns);
        fputc('\n', f);
        e->native++;
        return;
    }
    if (k.kind == K_EXEC || k.kind == K_UNKNOWN) {
        exec(e, a, npc, ns, k.kind == K_UNKNOWN);
        return;
    }
    if (k.kind == K_SYSCALL) {
        fprintf(f, "  c->stop = ALG_STOP_SYSCALL; c->stop_arg = 0x%Xu; c->stop_pc = 0x%08Xu; c->steps -= %uu;"
                   " c->pc = %s; c->npc = c->pc + 4; return;\n", (inst >> 6) & 0xFFFFF, a, ns - 1, npc);
        e->native++;
        return;
    }
    if (k.kind == K_BREAK) {
        fprintf(f, "  c->stop = ALG_STOP_BREAK; c->stop_arg = 0x%Xu; ", (inst >> 6) & 0xFFFFF);
        fault(e, a, npc, ns);
        fputc('\n', f);
        e->native++;
        return;
    }
    e->native++;
    fputs("  ", f);
    switch (op) {
    case 0x00:
        switch (FUNCT(inst)) {
        case 0x00: if (W(d)) fprintf(f, "R[%u] = R[%u] << %u;", d, t, sa); break;
        case 0x02:
            if (W(d)) fprintf(f, !sa ? "R[%u] = R[%u];" : (s & 1) ? "R[%u] = ALG_ROTR_K(R[%u], %uu);" : "R[%u] = R[%u] >> %u;", d, t, sa);
            break;
        case 0x03: if (W(d)) fprintf(f, sa ? "R[%u] = ALG_SRA_K(R[%u], %uu);" : "R[%u] = R[%u];", d, t, sa); break;
        case 0x04: if (W(d)) fprintf(f, "R[%u] = R[%u] << (R[%u] & 31);", d, t, s); break;
        case 0x06: if (W(d)) fprintf(f, (sa & 1) ? "R[%u] = alg_rotr(R[%u], R[%u]);" : "R[%u] = R[%u] >> (R[%u] & 31);", d, t, s); break;
        case 0x07: if (W(d)) fprintf(f, "R[%u] = alg_sra(R[%u], R[%u]);", d, t, s); break;
        case 0x0A: if (W(d)) fprintf(f, "if (R[%u] == 0) R[%u] = R[%u];", t, d, s); break;
        case 0x0B: if (W(d)) fprintf(f, "if (R[%u] != 0) R[%u] = R[%u];", t, d, s); break;
        case 0x0F: break;
        case 0x10: if (W(d)) fprintf(f, "R[%u] = c->hi;", d); break;
        case 0x11: fprintf(f, "c->hi = R[%u];", s); break;
        case 0x12: if (W(d)) fprintf(f, "R[%u] = c->lo;", d); break;
        case 0x13: fprintf(f, "c->lo = R[%u];", s); break;
        case 0x16: if (W(d)) fprintf(f, "R[%u] = alg_clz(R[%u]);", d, s); break;
        case 0x17: if (W(d)) fprintf(f, "R[%u] = alg_clz(~R[%u]);", d, s); break;
        case 0x18: fprintf(f, "ALG_MULT(c, R[%u], R[%u]);", s, t); break;
        case 0x19: fprintf(f, "ALG_MULTU(c, R[%u], R[%u]);", s, t); break;
        case 0x1A: fprintf(f, "alg_div(c, R[%u], R[%u]);", s, t); break;
        case 0x1B: fprintf(f, "alg_divu(c, R[%u], R[%u]);", s, t); break;
        case 0x1C: fprintf(f, "alg_madd(c, R[%u], R[%u]);", s, t); break;
        case 0x1D: fprintf(f, "alg_maddu(c, R[%u], R[%u]);", s, t); break;
        case 0x20: case 0x22:
            fprintf(f, "v_ = alg_%s_trap(c, R[%u], R[%u]); if (c->stop) ", FUNCT(inst) == 0x20 ? "add" : "sub", s, t);
            fault(e, a, npc, ns);
            if (W(d)) fprintf(f, " R[%u] = v_;", d);
            break;
        case 0x21: if (W(d)) fprintf(f, "R[%u] = R[%u] + R[%u];", d, s, t); break;
        case 0x23: if (W(d)) fprintf(f, "R[%u] = R[%u] - R[%u];", d, s, t); break;
        case 0x24: if (W(d)) fprintf(f, "R[%u] = R[%u] & R[%u];", d, s, t); break;
        case 0x25: if (W(d)) fprintf(f, "R[%u] = R[%u] | R[%u];", d, s, t); break;
        case 0x26: if (W(d)) fprintf(f, "R[%u] = R[%u] ^ R[%u];", d, s, t); break;
        case 0x27: if (W(d)) fprintf(f, "R[%u] = ~(R[%u] | R[%u]);", d, s, t); break;
        case 0x2A: if (W(d)) fprintf(f, "R[%u] = ALG_SLT(R[%u], R[%u]);", d, s, t); break;
        case 0x2B: if (W(d)) fprintf(f, "R[%u] = R[%u] < R[%u];", d, s, t); break;
        case 0x2C: if (W(d)) fprintf(f, "R[%u] = ALG_MAX(R[%u], R[%u]);", d, s, t); break;
        case 0x2D: if (W(d)) fprintf(f, "R[%u] = ALG_MIN(R[%u], R[%u]);", d, s, t); break;
        case 0x2E: fprintf(f, "alg_msub(c, R[%u], R[%u]);", s, t); break;
        case 0x2F: fprintf(f, "alg_msubu(c, R[%u], R[%u]);", s, t); break;
        default: {   /* traps */
            static const char *const cond[] = {"(int32_t)R[%u] >= (int32_t)R[%u]", "R[%u] >= R[%u]", "(int32_t)R[%u] < (int32_t)R[%u]",
                                               "R[%u] < R[%u]", "R[%u] == R[%u]", "", "R[%u] != R[%u]"};
            fputs("if (", f);
            fprintf(f, cond[FUNCT(inst) - 0x30], s, t);
            fprintf(f, ") { c->stop = ALG_STOP_TRAP; c->stop_arg = 0x%08Xu; ", inst);
            fault(e, a, npc, ns);
            fputs(" }", f);
            break;
        }
        }
        break;
    case 0x08:
        fprintf(f, "v_ = alg_add_trap(c, R[%u], 0x%08Xu); if (c->stop) ", s, IMM(inst));
        fault(e, a, npc, ns);
        if (W(t)) fprintf(f, " R[%u] = v_;", t);
        break;
    case 0x09: if (W(t)) fprintf(f, "R[%u] = R[%u] + 0x%08Xu;", t, s, IMM(inst)); break;
    case 0x0A: if (W(t)) fprintf(f, "R[%u] = ALG_SLT(R[%u], 0x%08Xu);", t, s, IMM(inst)); break;
    case 0x0B: if (W(t)) fprintf(f, "R[%u] = R[%u] < 0x%08Xu;", t, s, IMM(inst)); break;
    case 0x0C: if (W(t)) fprintf(f, "R[%u] = R[%u] & 0x%Xu;", t, s, IMMU(inst)); break;
    case 0x0D: if (W(t)) fprintf(f, "R[%u] = R[%u] | 0x%Xu;", t, s, IMMU(inst)); break;
    case 0x0E: if (W(t)) fprintf(f, "R[%u] = R[%u] ^ 0x%Xu;", t, s, IMMU(inst)); break;
    case 0x0F: if (W(t)) fprintf(f, "R[%u] = 0x%08Xu;", t, IMMU(inst) << 16); break;
    case 0x11: {
        uint32_t ft = t, fs = d, fd = sa;
        switch (s) {
        case 0x00: if (W(t)) fprintf(f, "R[%u] = c->fpr.u[%u];", t, fs); break;
        case 0x02: if (W(t)) fprintf(f, "R[%u] = %s;", t, fs == 31 ? "c->fcr31" : fs == 0 ? "0x00003351u" : "0"); break;
        case 0x04: fprintf(f, "c->fpr.u[%u] = R[%u];", fs, t); break;
        case 0x06: if (fs == 31) fprintf(f, "c->fcr31 = R[%u] & 0x0183FFFFu;", t); break;
        case 0x10:
            switch (FUNCT(inst)) {
            case 0x00: fprintf(f, "{ float x_ = c->fpr.f[%u] + c->fpr.f[%u]; c->fpr.f[%u] = x_; }", fs, ft, fd); break;
            case 0x01: fprintf(f, "{ float x_ = c->fpr.f[%u] - c->fpr.f[%u]; c->fpr.f[%u] = x_; }", fs, ft, fd); break;
            case 0x02: fprintf(f, "{ float x_ = c->fpr.f[%u] * c->fpr.f[%u]; c->fpr.f[%u] = x_; }", fs, ft, fd); break;
            case 0x03: fprintf(f, "{ float x_ = c->fpr.f[%u] / c->fpr.f[%u]; c->fpr.f[%u] = x_; }", fs, ft, fd); break;
            case 0x04: fprintf(f, "c->fpr.f[%u] = rw_rt_g->f_sqrtf(c->fpr.f[%u]);", fd, fs); break;
            case 0x05: fprintf(f, "c->fpr.u[%u] = c->fpr.u[%u] & 0x7FFFFFFFu;", fd, fs); break;
            case 0x06: fprintf(f, "c->fpr.u[%u] = c->fpr.u[%u];", fd, fs); break;
            case 0x07: fprintf(f, "c->fpr.u[%u] = c->fpr.u[%u] ^ 0x80000000u;", fd, fs); break;
            case 0x0C: case 0x0D: case 0x0E: case 0x0F:
                fprintf(f, "c->fpr.u[%u] = alg_f2i(c->fpr.f[%u], %u);", fd, fs, FUNCT(inst) - 0x0C); break;
            case 0x24: fprintf(f, "c->fpr.u[%u] = alg_f2i(c->fpr.f[%u], (int)(c->fcr31 & 3));", fd, fs); break;
            default:   /* c.cond.s */
                fprintf(f, "if (alg_fcmp(c->fpr.f[%u], c->fpr.f[%u], %u)) c->fcr31 |= 1u << 23; else c->fcr31 &= ~(1u << 23);",
                        fs, ft, FUNCT(inst) & 7);
                break;
            }
            break;
        default:   /* cvt.s.w */
            fprintf(f, "{ float x_ = (float)(int32_t)c->fpr.u[%u]; c->fpr.f[%u] = x_; }", fs, fd);
            break;
        }
        break;
    }
    case 0x1C:
        if (FUNCT(inst) == 0x24) { if (W(t)) fprintf(f, "R[%u] = c->ic;", t); }
        else fprintf(f, "c->ic = R[%u];", t);
        break;
    case 0x1F:
        switch (FUNCT(inst)) {
        case 0x00: if (W(t)) fprintf(f, "R[%u] = ALG_EXT_M(R[%u], %uu, 0x%Xu);", t, s, sa, ALG_FIELD_MASK(d + 1)); break;
        case 0x04: if (W(t) && d >= sa) fprintf(f, "R[%u] = ALG_INS_M(R[%u], R[%u], %uu, 0x%Xu);", t, t, s, sa, ALG_FIELD_MASK(d - sa + 1)); break;
        default: {
            const char *fn = sa == 0x02 ? "alg_wsbh" : sa == 0x03 ? "alg_wsbw" : sa == 0x10 ? "ALG_SEB" : sa == 0x14 ? "alg_bitrev" : "ALG_SEH";
            if (W(d)) fprintf(f, "R[%u] = %s(R[%u]);", d, fn, t);
            break;
        }
        }
        break;
    case 0x2F: break;   /* cache */
    default: {          /* loads and stores */
        const char *rd = NULL, *wr = NULL, *ext = "";
        bool merge = false, fpu = false;
        switch (op) {
        case 0x20: rd = "alg_rd8"; ext = "alg_seb"; break;
        case 0x21: rd = "alg_rd16"; ext = "alg_seh"; break;
        case 0x22: rd = "alg_lwl"; merge = true; break;
        case 0x23: case 0x30: rd = "alg_rd32"; break;
        case 0x24: rd = "alg_rd8"; break;
        case 0x25: rd = "alg_rd16"; break;
        case 0x26: rd = "alg_lwr"; merge = true; break;
        case 0x31: rd = "alg_rd32"; fpu = true; break;
        case 0x28: wr = "alg_wr8"; break;
        case 0x29: wr = "alg_wr16"; break;
        case 0x2A: wr = "alg_swl"; break;
        case 0x2B: case 0x38: wr = "alg_wr32"; break;
        case 0x2E: wr = "alg_swr"; break;
        case 0x39: wr = "alg_wr32"; fpu = true; break;
        default: break;
        }
        fprintf(f, "ea_ = R[%u] + 0x%08Xu; ", s, IMM(inst));
        /* plain loads and stores: the fast path in place (one page lookup), the function for the rest */
        static const char *const align[5] = {"", "", " && !(ea_ & 1u)", "", " && !(ea_ & 3u)"};
        if (rd && !merge) {
            int n = rd[6] == '8' ? 1 : rd[6] == '1' ? 2 : 4;
            fprintf(f, "pg_ = ALG_PG(c, ea_); if (pg_%s) v_ = ALG_LD%d(pg_ + ALG_OFF(ea_)); else { v_ = %s(c, ea_); if (c->stop) ",
                    align[n], n * 8, rd);
            fault(e, a, npc, ns);
            fputs(" }", f);
            if (fpu) fprintf(f, " c->fpr.u[%u] = v_;", t);
            else if (W(t)) fprintf(f, " R[%u] = %s(v_);", t, ext[0] ? (ext[6] == 'b' ? "ALG_SEB" : "ALG_SEH") : "");
        } else if (rd) {
            fprintf(f, "v_ = %s(c, ea_, R[%u]); if (c->stop) ", rd, t);
            fault(e, a, npc, ns);
            if (W(t)) fprintf(f, " R[%u] = %s(v_);", t, ext);
        } else if (wr[6] != 'l' && wr[6] != 'r') {
            int n = wr[6] == '8' ? 1 : wr[6] == '1' ? 2 : 4;
            fprintf(f, "pg_ = ALG_PG(c, ea_); if (pg_%s) ALG_ST%d(pg_ + ALG_OFF(ea_), %s[%u]); else { %s(c, ea_, %s[%u]); if (c->stop) ",
                    align[n], n * 8, fpu ? "c->fpr.u" : "R", t, wr, fpu ? "c->fpr.u" : "R", t);
            fault(e, a, npc, ns);
            fputs(" }", f);
            if (op == 0x38 && W(t)) fprintf(f, " R[%u] = 1;", t);   /* sc always succeeds (one CPU) */
        } else {
            fprintf(f, "%s(c, ea_, R[%u]); if (c->stop) ", wr, t);
            fault(e, a, npc, ns);
        }
        break;
    }
    }
    fputc('\n', f);
}

/* The condition of a branch (op, inst) as C. */
static void branch_cond(FILE *f, uint32_t inst)
{
    uint32_t op = inst >> 26, s = RS(inst), t = RT(inst);
    switch (op) {
    case 0x01: fprintf(f, (t & 1) ? "(int32_t)R[%u] >= 0" : "(int32_t)R[%u] < 0", s); break;
    case 0x04: case 0x14: fprintf(f, "R[%u] == R[%u]", s, t); break;
    case 0x05: case 0x15: fprintf(f, "R[%u] != R[%u]", s, t); break;
    case 0x06: case 0x16: fprintf(f, "(int32_t)R[%u] <= 0", s); break;
    case 0x07: case 0x17: fprintf(f, "(int32_t)R[%u] > 0", s); break;
    case 0x11: fprintf(f, (t & 1) ? "(c->fcr31 >> 23) & 1" : "!((c->fcr31 >> 23) & 1)"); break;
    case 0x12: fprintf(f, "((c->vctl[3] >> %u) & 1) == %u", (inst >> 18) & 7, (inst >> 16) & 1); break;
    default: fputs("1", f); break;
    }
}

/* A nested call to tg_ that should come back to ret. A constant target (jal, bal) is a function
   entry, so its function is called by name; a register's (jalr) is looked up. */
static void call(em *e, uint32_t ret, bool known, uint32_t target)
{
    fputs("  c->pc = tg_; c->npc = tg_ + 4;\n", e->f);
    if (known) fprintf(e->f, "  { void f_%08X(alg_cpu *c_); if (c->native_depth >= %d) return;"
                             " c->native_depth++; f_%08X(c); c->native_depth--; }\n", target, CALL_DEPTH, target);
    else fprintf(e->f, "  { alg_native_fn fn_ = rw_find(c, tg_); if (!fn_ || c->native_depth >= %d) return;"
                       " c->native_depth++; fn_(c); c->native_depth--; }\n", CALL_DEPTH);
    fprintf(e->f, "  if (c->stop || c->pc != 0x%08Xu || c->npc != 0x%08Xu) return;\n  ", ret, ret + 4);
    transfer(e, ret);
    fputc('\n', e->f);
}

static void emit_block(em *e, uint32_t b)
{
    cg *g = e->g;
    FILE *f = e->f;
    uint32_t a = b, n = 0, w = 0, i = 0;
    enum { END_FALL, END_EXIT, END_STOP, END_BRANCH, END_BAIL } end = END_EXIT;
    /* how far the block goes, and its length in steps */
    for (;;) {
        dec d;
        if (a != b && is_block(e, a)) { end = END_FALL; break; }
        if (!in_text(g, a) || g->seen[widx(g, a)] != g->stamp || (a != e->entry && a != b && g->entry[widx(g, a)])) { end = END_EXIT; break; }
        if (!fetch(g->c, a, &w)) { end = END_EXIT; break; }
        d = decode(w, a);
        if (d.kind == K_PLAIN || d.kind == K_EXEC) { n++; a += 4; continue; }
        if (d.kind == K_UNKNOWN || d.kind == K_SYSCALL || d.kind == K_BREAK) { n++; end = END_STOP; break; }
        {
            uint32_t dw;
            if (!fetch(g->c, a + 4, &dw) || is_control(decode(dw, a + 4).kind)) { end = END_BAIL; break; }
        }
        n += 2;
        end = END_BRANCH;
        break;
    }
    fprintf(f, "L_%08X:\n", b);
    if (n) fprintf(f, "  if (c->steps + %uu > c->step_end) { c->pc = 0x%08Xu; c->npc = 0x%08Xu; return; }\n  c->steps += %uu;\n",
                   n, b, b + 4, n);
    for (a = b; ; a += 4, i++) {
        char npc[16];
        dec d;
        if (end != END_STOP && end != END_BRANCH && a >= b + 4 * n) break;
        if (!fetch(g->c, a, &w)) break;
        d = decode(w, a);
        snprintf(npc, sizeof npc, "0x%08Xu", a + 4);
        if (!is_control(d.kind)) {
            emit_op(e, w, a, npc, n - i);
            if (d.kind == K_UNKNOWN || d.kind == K_SYSCALL || d.kind == K_BREAK) return;
            if (a + 4 >= b + 4 * n && end != END_BRANCH) break;
            continue;
        }
        /* the branch at a, its delay slot at a + 4 */
        {
            uint32_t inst = w, dw = 0, ret = a + 8;
            const char *dnpc;
            char cnpc[40];
            e->insns++;
            e->native++;
            fetch(g->c, a + 4, &dw);
            if (d.kind == K_JUMPREG) fprintf(f, "  tk_ = 1; tg_ = R[%u];", RS(inst));
            else if (d.kind == K_JUMP) fprintf(f, "  tk_ = 1; tg_ = 0x%08Xu;", d.target);
            else { fputs("  tk_ = ", f); branch_cond(f, inst); fprintf(f, "; tg_ = 0x%08Xu;", d.target); }
            if (d.link) {
                uint32_t lr = d.kind == K_JUMPREG ? RD(inst) : 31;
                if (W(lr)) fprintf(f, " R[%u] = 0x%08Xu;", lr, ret);
            }
            fputc('\n', f);
            if (d.likely) {
                fputs("  if (!tk_) { c->steps -= 1u; ", f);
                transfer(e, ret);
                fputs(" }\n", f);
            }
            if (d.kind == K_BRANCH && !d.likely) { snprintf(cnpc, sizeof cnpc, "(tk_ ? tg_ : 0x%08Xu)", ret); dnpc = cnpc; }
            else dnpc = "tg_";
            emit_op(e, dw, a + 4, dnpc, n - i - 1);
            if (decode(dw, a + 4).kind == K_UNKNOWN || decode(dw, a + 4).kind == K_SYSCALL) return;
            if (d.link) {
                if (d.kind == K_BRANCH) fputs("  if (tk_) {\n", f);
                call(e, ret, d.kind != K_JUMPREG && in_text(g, d.target) && g->entry[widx(g, d.target)], d.target);
                if (d.kind == K_BRANCH) { fputs("  }\n  ", f); transfer(e, ret); fputc('\n', f); }
            } else if (d.kind == K_JUMPREG && RS(inst) == 31) {   /* a return: to the native caller, if any */
                fputs("  c->pc = tg_; c->npc = tg_ + 4; return;\n", f);
            } else if (d.kind == K_JUMPREG) {
                /* a jump through a register (jump tables, tail calls): on in this function when the
                   target is one of its blocks, else in the target's, nested; returning to alg_run
                   would unwind every native caller, each to be entered again from there */
                fputs("  c->pc = tg_; c->npc = tg_ + 4; jr_ = 1; goto dispatch_;\n", f);
            } else if (d.kind == K_JUMP) {
                fputs("  ", f); transfer(e, d.target); fputc('\n', f);
            } else {
                fputs("  if (tk_) ", f); transfer(e, d.target); fputs("\n  ", f);
                transfer(e, ret);
                fputc('\n', f);
            }
            return;
        }
    }
    /* the block ran into another block, another function or the end of what was explored */
    a = b + 4 * n;
    fputs("  ", f);
    if (end == END_FALL) transfer(e, a);
    else fprintf(f, "{ c->pc = 0x%08Xu; c->npc = 0x%08Xu; return; }", a, a + 4);
    fputc('\n', f);
}

static int cmp_u32(const void *x, const void *y)
{
    uint32_t a = *(const uint32_t *)x, b = *(const uint32_t *)y;
    return a < b ? -1 : a > b;
}

static int cmp_u64(const void *x, const void *y)
{
    uint64_t a = *(const uint64_t *)x, b = *(const uint64_t *)y;
    return a < b ? -1 : a > b;
}

static void emit_function(em *e, uint32_t entry, u32s *table_pc, u32s *table_fn, uint32_t fn_index)
{
    cg *g = e->g;
    FILE *f = e->f;
    uint32_t words[512], n = 0, param = 0, resume_off = 0;
    int known, resume = KNOWN_NONE;
    explore(g, entry, true, NULL, NULL, MAX_FN_INSNS);
    qsort(g->blocks.v, g->blocks.n, sizeof *g->blocks.v, cmp_u32);
    e->entry = entry;
    /* a known routine (recomp/known.h) runs natively when it can, from its entry */
    while (n < 512 && in_text(g, entry + 4 * n) && fetch(g->c, entry + 4 * n, &words[n])) n++;
    known = known_match(words, n, &param);
    if (known != KNOWN_NONE) {
        LOGI(SUB_CPU, "recompiler: %s at 0x%08X runs natively", known_name(known), entry);
        e->known++;
        resume = known_resume(known, &resume_off);
    }
    /* entered at any block: the entry itself first (calls), then a switch (TinyCC: a binary search) */
    fprintf(f, "\nvoid f_%08X(alg_cpu *c_)\n{\n  (void)c_;\n  uint32_t tk_ = 0, tg_ = 0, ea_ = 0, v_ = 0, ex_ = 0, nx_ = 0, jr_ = 0; uint64_t ns_ = 0; uint8_t *pg_ = 0;\n", entry);
    if (known != KNOWN_NONE)
        fprintf(f, "dispatch_:\n  if (c->pc == 0x%08Xu) { if (rw_rt_g->known(c, %d, 0x%08Xu)) return; goto L_%08X; }\n  switch (c->pc) {\n",
                entry, known, param, entry);
    else
        fprintf(f, "dispatch_:\n  if (c->pc == 0x%08Xu) goto L_%08X;\n  switch (c->pc) {\n", entry, entry);
    for (size_t k = 0; k < g->blocks.n; k++) {
        if (resume != KNOWN_NONE && g->blocks.v[k] == entry + resume_off)   /* and resumed there */
            fprintf(f, "  case 0x%08Xu: if (rw_rt_g->known(c, %d, 0x%08Xu)) return; goto L_%08X;\n",
                    g->blocks.v[k], resume, param, g->blocks.v[k]);
        else
            fprintf(f, "  case 0x%08Xu: goto L_%08X;\n", g->blocks.v[k], g->blocks.v[k]);
        push(table_pc, g->blocks.v[k]);
        push(table_fn, fn_index);
    }
    fprintf(f, "  default: break;\n  }\n  if (!jr_) return;\n"
               "  { alg_native_fn fn_ = rw_find(c, c->pc); if (!fn_ || c->native_depth >= %d) return;"
               " c->native_depth++; fn_(c); c->native_depth--; return; }\n", CALL_DEPTH);
    for (size_t k = 0; k < g->blocks.n; k++) emit_block(e, g->blocks.v[k]);
    fputs("fault_:\n  c->steps -= ns_; c->pc = ex_; c->npc = nx_; c->stop_pc = ex_; return;\n}\n", f);
}

static const char HEADER[] =
    "/* Generated by Red-Wings's recompiler (recomp/codegen.c) from the game's code: not game data,\n"
    "   but made from it, so never committed. */\n"
    "#define RW_GENERATED 1\n"
    "#include \"rw_rt.h\"\n"
    "#include \"allegrex_ops.h\"\n"
    "#define R c->r\n"
    "extern const rw_rt *rw_rt_g;\n"
    "static inline alg_native_fn rw_find(alg_cpu *c, uint32_t pc)\n"
    "{ uint32_t i = (pc - c->native_base) >> 2; return !(pc & 3) && i < c->native_count ? c->native[i] : (alg_native_fn)0; }\n"
    /* The CPU at a fixed address (the module's own, rw_module.cpu): TinyCC keeps nothing in
       registers, so through a pointer every field costs a load of the pointer, an add and the
       access; at a fixed address it is one access. */
    "#ifndef _WIN32\n__attribute__((visibility(\"hidden\")))\n#endif\n"
    "extern alg_cpu rw_cpu;\n"
    "#define c (&rw_cpu)\n";

static char *dup_path(const char *s)
{
    size_t n = strlen(s) + 1;
    char *d = malloc(n);
    if (d) memcpy(d, s, n);
    return d;
}

bool cg_generate(const alg_cpu *c, const cg_module *m, const char *out_dir, char ***files_out, int *nfiles_out,
                 cg_stats *st, char *msg, size_t cap)
{
    cg g;
    u32s queue = {0}, calls = {0}, ptrs = {0}, funcs = {0}, tpc = {0}, tfn = {0};
    char **files = NULL, path[RW_PATH_MAX], name[32];
    int nfiles = 0, per = m->funcs_per_file > 0 ? m->funcs_per_file : 250;
    bool ok = false;
    FILE *f = NULL;
    em e = {0};

    memset(st, 0, sizeof *st);
    memset(&g, 0, sizeof g);
    g.c = c;
    g.m = m;
    g.words = m->text_size / 4;
    g.entry = calloc(g.words + 1, 1);
    g.cand = calloc(g.words + 1, 1);
    g.blk = calloc(g.words + 1, sizeof *g.blk);
    g.seen = calloc(g.words + 1, sizeof *g.seen);
    if (!g.entry || !g.cand || !g.blk || !g.seen) { snprintf(msg, cap, "out of memory"); goto done; }
    if (!fs_mkdirs(out_dir)) { snprintf(msg, cap, "can't create %.400s", out_dir); goto done; }

    /* the entries: given, then every call target, then plausible pointers, until nothing new */
    for (size_t k = 0; k < m->nentries; k++)
        if (in_text(&g, m->entries[k]) && !g.entry[widx(&g, m->entries[k])]) {
            g.entry[widx(&g, m->entries[k])] = 1;
            push(&queue, m->entries[k]);
        }
    for (uint32_t a = m->data & ~3u; a + 4 <= m->data + m->data_size; a += 4) {
        uint32_t w;
        if (fetch(c, a, &w) && in_text(&g, w) && !g.cand[widx(&g, w)]) { g.cand[widx(&g, w)] = 1; push(&ptrs, w); }
    }
    for (size_t pass = 0;; pass++) {
    for (;;) {
        while (queue.n) {
            uint32_t a = queue.v[--queue.n];
            calls.n = 0;
            explore(&g, a, false, &calls, &ptrs, MAX_FN_INSNS);
            for (size_t k = 0; k < calls.n; k++)
                if (in_text(&g, calls.v[k]) && !g.entry[widx(&g, calls.v[k])]) {
                    g.entry[widx(&g, calls.v[k])] = 1;
                    push(&queue, calls.v[k]);
                }
        }
        if (!ptrs.n) break;
        while (ptrs.n) {
            uint32_t a = ptrs.v[--ptrs.n];
            if (!g.entry[widx(&g, a)] && plausible(&g, a)) {
                g.entry[widx(&g, a)] = 1;
                push(&queue, a);
                st->pointer_entries++;
            }
        }
        if (!queue.n) break;
    }
    /* the hints: only one no function reaches becomes a function, and what it calls is found as
       above. One inside the code some function reaches is left out (codegen 8): those are where a time
       slice ended in the middle of a block (the interpreter runs the last few instructions of a slice,
       and the next slice starts there), and every return point and branch target is a block start
       already. Made functions (before codegen 7), each hint split the code it fell in, so a loop the
       interpreter had once entered in the middle ran one instruction per function (the game's byte
       copy at EU 0x089FFA3C); made block starts (codegen 7), they cut the game's hot loops into blocks
       of one instruction after a few sessions, each with its own budget check (2026-12-10: the SHA-256
       at USA 0x08A062F0, which the game runs as a battle starts, 6,603 block starts in one function;
       the generated code ran about half as fast). A slice that ends inside a block now goes on in the
       interpreter to the next block start, a few instructions. */
    {
        u32s seen = {0};
        size_t added = 0;
        uint8_t *covered = m->nhints ? calloc(g.words + 1, 1) : NULL;
        if (covered) {
            g.visit = &seen;
            for (uint32_t k = 0; k < g.words; k++) {
                if (!g.entry[k]) continue;
                seen.n = 0;
                explore(&g, m->text + 4 * k, true, NULL, NULL, MAX_FN_INSNS);
                for (size_t i = 0; i < seen.n; i++) covered[widx(&g, seen.v[i])] = 1;
            }
            g.visit = NULL;
            for (size_t k = 0; k < m->nhints; k++) {
                uint32_t h = m->hints[k];
                if (!in_text(&g, h) || g.entry[widx(&g, h)]) continue;
                if (covered[widx(&g, h)]) continue;
                g.entry[widx(&g, h)] = 1;
                push(&queue, h);
                added++;
            }
        }
        free(covered);
        free(seen.v);
        if (!added || pass > 8) break;
        /* new functions may cover earlier hints, which made functions all the same: harmless */
    }
    }
    for (uint32_t k = 0; k < g.words; k++)
        if (g.entry[k]) push(&funcs, m->text + 4 * k);

    /* the C: functions in files of per, then the main file with the table and the export */
    memset(&e, 0, sizeof e);
    e.g = &g;
    for (size_t k = 0; k < funcs.n; k++) {
        if (k % (size_t)per == 0) {
            char **nf;
            if (f && fclose(f) != 0) { f = NULL; snprintf(msg, cap, "can't write %.400s", path); goto done; }
            snprintf(name, sizeof name, "rw_gen_%d.c", nfiles + 1);
            if (!fs_join(path, out_dir, name) || !(f = fs_open(path, "wb"))) { f = NULL; snprintf(msg, cap, "can't write %.400s", path); goto done; }
            nf = realloc(files, (size_t)(nfiles + 2) * sizeof *files);
            if (!nf) { snprintf(msg, cap, "out of memory"); goto done; }
            files = nf;
            files[nfiles++] = dup_path(path);
            fputs(HEADER, f);
            e.f = f;
        }
        emit_function(&e, funcs.v[k], &tpc, &tfn, (uint32_t)k);
    }
    if (f && fclose(f) != 0) { f = NULL; snprintf(msg, cap, "can't write %.400s", path); goto done; }
    f = NULL;

    if (!fs_join(path, out_dir, "rw_gen_0.c") || !(f = fs_open(path, "wb"))) { f = NULL; snprintf(msg, cap, "can't write %.400s", path); goto done; }
    {
        char **nf = realloc(files, (size_t)(nfiles + 2) * sizeof *files);
        if (!nf) { snprintf(msg, cap, "out of memory"); goto done; }
        files = nf;
        files[nfiles++] = dup_path(path);
    }
    fputs(HEADER, f);
    fputs("const rw_rt *rw_rt_g;\n"
          "#ifndef _WIN32\n__attribute__((visibility(\"hidden\")))\n#endif\n"
          "alg_cpu rw_cpu;\n"
          "double rw_m_nearbyint(double x) { return rw_rt_g->f_nearbyint(x); }\n"
          "double rw_m_trunc(double x) { return rw_rt_g->f_trunc(x); }\n"
          "double rw_m_ceil(double x) { return rw_rt_g->f_ceil(x); }\n"
          "double rw_m_floor(double x) { return rw_rt_g->f_floor(x); }\n", f);
    for (size_t k = 0; k < funcs.n; k++) fprintf(f, "void f_%08X(alg_cpu *c_);\n", funcs.v[k]);
    {
        /* the table, sorted by pc; a block two functions share goes to the first */
        size_t n = tpc.n, kept = 0;
        uint64_t *pairs = malloc((n + 1) * sizeof *pairs);
        if (!pairs) { snprintf(msg, cap, "out of memory"); goto done; }
        for (size_t k = 0; k < n; k++) pairs[k] = (uint64_t)tpc.v[k] << 32 | tfn.v[k];
        qsort(pairs, n, sizeof *pairs, cmp_u64);
        fputs("static const rw_entry rw_entries[] = {\n", f);
        for (size_t k = 0; k < n; k++) {
            uint32_t pc = (uint32_t)(pairs[k] >> 32);
            if (k && (uint32_t)(pairs[k - 1] >> 32) == pc) continue;
            fprintf(f, "  {0x%08Xu, f_%08X},\n", pc, funcs.v[(uint32_t)pairs[k]]);
            kept++;
        }
        if (!kept) fputs("  {0u, 0},\n", f);
        fprintf(f, "};\nstatic const rw_module rw_mod = {RW_MODULE_ABI, \"%s\", %uu, rw_entries, &rw_cpu};\n"
                   "#if defined(_WIN32)\n__declspec(dllexport)\n#else\n__attribute__((visibility(\"default\")))\n#endif\n"
                   "const rw_module *rw_module_main(const rw_rt *rt)\n"
                   "{\n  if (!rt || rt->abi != RW_MODULE_ABI) return 0;\n  rw_rt_g = rt;\n  return &rw_mod;\n}\n",
                m->build_id ? m->build_id : "", (unsigned)kept);
        free(pairs);
        st->entries = kept;
    }
    if (fclose(f) != 0) { f = NULL; snprintf(msg, cap, "can't write %.400s", path); goto done; }
    f = NULL;
    ok = true;
done:
    if (f) fclose(f);
    if (ok) {
        st->functions = (int)funcs.n;
        st->files = nfiles;
        st->instructions = e.insns;
        st->native = e.native;
        *files_out = files;
        *nfiles_out = nfiles;
    } else {
        for (int k = 0; k < nfiles; k++) free(files[k]);
        free(files);
    }
    free(queue.v); free(calls.v); free(ptrs.v); free(funcs.v); free(tpc.v); free(tfn.v);
    free(g.entry); free(g.cand); free(g.blk); free(g.seen); free(g.blocks.v); free(g.stack.v);
    return ok;
}
