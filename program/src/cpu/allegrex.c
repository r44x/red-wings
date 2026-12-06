/* The Allegrex interpreter: the reference the recompiler will be checked against. Opcode map from
   the MIPS32 architecture manuals; the Allegrex additions (min/max, clz/clo and madd/msub in
   SPECIAL, rotr/rotrv, ext/ins/seb/seh/wsbh/wsbw/bitrev, mfic/mtic) from public Allegrex
   documentation. Delay slots: pc runs, npc is the next instruction, a taken branch sets the one
   after that (next_npc). */
#include "cpu/allegrex.h"
#include "cpu/allegrex_ops.h"

#include <stdio.h>

#define RS ((inst >> 21) & 31)
#define RT ((inst >> 16) & 31)
#define RD ((inst >> 11) & 31)
#define SA ((inst >> 6) & 31)
#define FUNCT (inst & 63)
#define IMM ((uint32_t)(int32_t)(int16_t)(inst & 0xFFFF))
#define IMMU (inst & 0xFFFFu)
#define FT RT
#define FS RD
#define FD SA

static void stop(alg_cpu *c, alg_stop s, uint32_t arg)
{
    if (!c->stop) { c->stop = s; c->stop_arg = arg; }
}

static void branch(alg_cpu *c, bool taken, uint32_t inst, bool likely)
{
    if (taken) c->next_npc = c->npc + (IMM << 2);
    else if (likely) { c->npc += 4; c->next_npc = c->npc + 4; }   /* the delay slot is skipped */
}

static void link(alg_cpu *c, int reg) { c->r[reg] = c->pc + 8; }

static void special(alg_cpu *c, uint32_t inst)
{
    uint32_t *r = c->r, s = r[RS], t = r[RT];
    switch (FUNCT) {
    case 0x00: r[RD] = t << SA; break;                                          /* sll */
    case 0x02: r[RD] = (RS & 1) ? alg_rotr(t, SA) : t >> SA; break;             /* srl / rotr */
    case 0x03: r[RD] = alg_sra(t, SA); break;                                   /* sra */
    case 0x04: r[RD] = t << (s & 31); break;                                    /* sllv */
    case 0x06: r[RD] = (SA & 1) ? alg_rotr(t, s) : t >> (s & 31); break;        /* srlv / rotrv */
    case 0x07: r[RD] = alg_sra(t, s); break;                                    /* srav */
    case 0x08: c->next_npc = s; break;                                          /* jr */
    case 0x09: c->next_npc = s; link(c, (int)RD); break;                        /* jalr */
    case 0x0A: if (t == 0) r[RD] = s; break;                                    /* movz */
    case 0x0B: if (t != 0) r[RD] = s; break;                                    /* movn */
    case 0x0C: stop(c, ALG_STOP_SYSCALL, (inst >> 6) & 0xFFFFF); break;         /* syscall */
    case 0x0D: stop(c, ALG_STOP_BREAK, (inst >> 6) & 0xFFFFF); break;           /* break */
    case 0x0F: break;                                                           /* sync */
    case 0x10: r[RD] = c->hi; break;
    case 0x11: c->hi = s; break;
    case 0x12: r[RD] = c->lo; break;
    case 0x13: c->lo = s; break;
    case 0x16: r[RD] = alg_clz(s); break;
    case 0x17: r[RD] = alg_clz(~s); break;                                      /* clo */
    case 0x18: alg_mult(c, s, t); break;
    case 0x19: alg_multu(c, s, t); break;
    case 0x1A: alg_div(c, s, t); break;
    case 0x1B: alg_divu(c, s, t); break;
    case 0x1C: alg_madd(c, s, t); break;
    case 0x1D: alg_maddu(c, s, t); break;
    case 0x20: { uint32_t v = alg_add_trap(c, s, t); if (!c->stop) r[RD] = v; break; }
    case 0x21: r[RD] = s + t; break;
    case 0x22: { uint32_t v = alg_sub_trap(c, s, t); if (!c->stop) r[RD] = v; break; }
    case 0x23: r[RD] = s - t; break;
    case 0x24: r[RD] = s & t; break;
    case 0x25: r[RD] = s | t; break;
    case 0x26: r[RD] = s ^ t; break;
    case 0x27: r[RD] = ~(s | t); break;
    case 0x2A: r[RD] = alg_slt(s, t); break;
    case 0x2B: r[RD] = alg_sltu(s, t); break;
    case 0x2C: r[RD] = alg_max(s, t); break;
    case 0x2D: r[RD] = alg_min(s, t); break;
    case 0x2E: alg_msub(c, s, t); break;
    case 0x2F: alg_msubu(c, s, t); break;
    case 0x30: if ((int32_t)s >= (int32_t)t) stop(c, ALG_STOP_TRAP, inst); break;   /* tge */
    case 0x31: if (s >= t) stop(c, ALG_STOP_TRAP, inst); break;                     /* tgeu */
    case 0x32: if ((int32_t)s < (int32_t)t) stop(c, ALG_STOP_TRAP, inst); break;    /* tlt */
    case 0x33: if (s < t) stop(c, ALG_STOP_TRAP, inst); break;                      /* tltu */
    case 0x34: if (s == t) stop(c, ALG_STOP_TRAP, inst); break;                     /* teq */
    case 0x36: if (s != t) stop(c, ALG_STOP_TRAP, inst); break;                     /* tne */
    default: stop(c, ALG_STOP_UNKNOWN, inst); break;
    }
}

static void regimm(alg_cpu *c, uint32_t inst)
{
    int32_t s = (int32_t)c->r[RS];
    switch (RT) {
    case 0x00: branch(c, s < 0, inst, false); break;                 /* bltz */
    case 0x01: branch(c, s >= 0, inst, false); break;                /* bgez */
    case 0x02: branch(c, s < 0, inst, true); break;                  /* bltzl */
    case 0x03: branch(c, s >= 0, inst, true); break;                 /* bgezl */
    case 0x10: link(c, 31); branch(c, s < 0, inst, false); break;    /* bltzal */
    case 0x11: link(c, 31); branch(c, s >= 0, inst, false); break;   /* bgezal */
    case 0x12: link(c, 31); branch(c, s < 0, inst, true); break;     /* bltzall */
    case 0x13: link(c, 31); branch(c, s >= 0, inst, true); break;    /* bgezall */
    default: stop(c, ALG_STOP_UNKNOWN, inst); break;
    }
}

static void cop1(alg_cpu *c, uint32_t inst)
{
    float *f = c->fpr.f;
    switch (RS) {
    case 0x00: c->r[RT] = c->fpr.u[FS]; return;                                     /* mfc1 */
    case 0x02: c->r[RT] = FS == 31 ? c->fcr31 : FS == 0 ? 0x00003351u : 0; return;  /* cfc1 */
    case 0x04: c->fpr.u[FS] = c->r[RT]; return;                                     /* mtc1 */
    case 0x06: if (FS == 31) c->fcr31 = c->r[RT] & 0x0183FFFFu; return;             /* ctc1 */
    case 0x08: {                                                                    /* bc1f/t(l) */
        bool cond = (c->fcr31 >> 23) & 1;
        switch (RT) {
        case 0: branch(c, !cond, inst, false); return;
        case 1: branch(c, cond, inst, false); return;
        case 2: branch(c, !cond, inst, true); return;
        case 3: branch(c, cond, inst, true); return;
        default: break;
        }
        break;
    }
    case 0x10:                                                                      /* .s */
        switch (FUNCT) {
        case 0x00: f[FD] = f[FS] + f[FT]; return;
        case 0x01: f[FD] = f[FS] - f[FT]; return;
        case 0x02: f[FD] = f[FS] * f[FT]; return;
        case 0x03: f[FD] = f[FS] / f[FT]; return;
        case 0x04: f[FD] = sqrtf(f[FS]); return;
        case 0x05: f[FD] = fabsf(f[FS]); return;
        case 0x06: c->fpr.u[FD] = c->fpr.u[FS]; return;                             /* mov.s: bits as they are */
        case 0x07: c->fpr.u[FD] = c->fpr.u[FS] ^ 0x80000000u; return;               /* neg.s */
        case 0x0C: c->fpr.u[FD] = alg_f2i(f[FS], 0); return;                        /* round.w.s */
        case 0x0D: c->fpr.u[FD] = alg_f2i(f[FS], 1); return;                        /* trunc.w.s */
        case 0x0E: c->fpr.u[FD] = alg_f2i(f[FS], 2); return;                        /* ceil.w.s */
        case 0x0F: c->fpr.u[FD] = alg_f2i(f[FS], 3); return;                        /* floor.w.s */
        case 0x24: c->fpr.u[FD] = alg_f2i(f[FS], (int)(c->fcr31 & 3)); return;      /* cvt.w.s */
        default:
            if (FUNCT >= 0x30) {                                                    /* c.cond.s */
                if (alg_fcmp(f[FS], f[FT], FUNCT & 7)) c->fcr31 |= 1u << 23;
                else c->fcr31 &= ~(1u << 23);
                return;
            }
            break;
        }
        break;
    case 0x14:                                                                      /* .w */
        if (FUNCT == 0x20) { f[FD] = (float)(int32_t)c->fpr.u[FS]; return; }        /* cvt.s.w */
        break;
    default: break;
    }
    stop(c, ALG_STOP_UNKNOWN, inst);
}

static void special3(alg_cpu *c, uint32_t inst)
{
    uint32_t *r = c->r;
    switch (FUNCT) {
    case 0x00: r[RT] = alg_ext(r[RS], SA, RD + 1); break;                           /* ext */
    case 0x04: if (RD >= SA) r[RT] = alg_ins(r[RT], r[RS], SA, RD - SA + 1);        /* ins */
               else stop(c, ALG_STOP_UNKNOWN, inst);
               break;
    case 0x20:                                                                      /* bshfl */
        switch (SA) {
        case 0x02: r[RD] = alg_wsbh(r[RT]); break;
        case 0x03: r[RD] = alg_wsbw(r[RT]); break;
        case 0x10: r[RD] = alg_seb(r[RT]); break;
        case 0x14: r[RD] = alg_bitrev(r[RT]); break;
        case 0x18: r[RD] = alg_seh(r[RT]); break;
        default: stop(c, ALG_STOP_UNKNOWN, inst); break;
        }
        break;
    default: stop(c, ALG_STOP_UNKNOWN, inst); break;
    }
}

void alg_step(alg_cpu *c)
{
    uint32_t inst, *r = c->r, ea;
    c->ring[c->ring_pos++ & 63] = c->pc;
    c->stop_pc = c->pc;
    inst = alg_rd32(c, c->pc);
    if (c->stop) return;
    c->next_npc = c->npc + 4;
    ea = r[RS] + IMM;
    switch (inst >> 26) {
    case 0x00: special(c, inst); break;
    case 0x01: regimm(c, inst); break;
    case 0x02: c->next_npc = (c->npc & 0xF0000000u) | (inst & 0x03FFFFFFu) << 2; break;               /* j */
    case 0x03: link(c, 31); c->next_npc = (c->npc & 0xF0000000u) | (inst & 0x03FFFFFFu) << 2; break; /* jal */
    case 0x04: branch(c, r[RS] == r[RT], inst, false); break;
    case 0x05: branch(c, r[RS] != r[RT], inst, false); break;
    case 0x06: branch(c, (int32_t)r[RS] <= 0, inst, false); break;
    case 0x07: branch(c, (int32_t)r[RS] > 0, inst, false); break;
    case 0x08: { uint32_t v = alg_add_trap(c, r[RS], IMM); if (!c->stop) r[RT] = v; break; }        /* addi */
    case 0x09: r[RT] = r[RS] + IMM; break;
    case 0x0A: r[RT] = alg_slt(r[RS], IMM); break;
    case 0x0B: r[RT] = alg_sltu(r[RS], IMM); break;
    case 0x0C: r[RT] = r[RS] & IMMU; break;
    case 0x0D: r[RT] = r[RS] | IMMU; break;
    case 0x0E: r[RT] = r[RS] ^ IMMU; break;
    case 0x0F: r[RT] = IMMU << 16; break;
    case 0x11: cop1(c, inst); break;
    case 0x14: branch(c, r[RS] == r[RT], inst, true); break;
    case 0x15: branch(c, r[RS] != r[RT], inst, true); break;
    case 0x16: branch(c, (int32_t)r[RS] <= 0, inst, true); break;
    case 0x17: branch(c, (int32_t)r[RS] > 0, inst, true); break;
    case 0x1C:                                                                          /* SPECIAL2 */
        if (FUNCT == 0x24) r[RT] = c->ic;                                               /* mfic */
        else if (FUNCT == 0x26) c->ic = r[RT];                                          /* mtic */
        else stop(c, ALG_STOP_UNKNOWN, inst);
        break;
    case 0x1F: special3(c, inst); break;
    case 0x20: { uint32_t v = alg_rd8(c, ea); if (!c->stop) r[RT] = alg_seb(v); break; }   /* lb */
    case 0x21: { uint32_t v = alg_rd16(c, ea); if (!c->stop) r[RT] = alg_seh(v); break; }  /* lh */
    case 0x22: { uint32_t v = alg_lwl(c, ea, r[RT]); if (!c->stop) r[RT] = v; break; }
    case 0x23: case 0x30: { uint32_t v = alg_rd32(c, ea); if (!c->stop) r[RT] = v; break; } /* lw, ll */
    case 0x24: { uint32_t v = alg_rd8(c, ea); if (!c->stop) r[RT] = v; break; }
    case 0x25: { uint32_t v = alg_rd16(c, ea); if (!c->stop) r[RT] = v; break; }
    case 0x26: { uint32_t v = alg_lwr(c, ea, r[RT]); if (!c->stop) r[RT] = v; break; }
    case 0x28: alg_wr8(c, ea, r[RT]); break;
    case 0x29: alg_wr16(c, ea, r[RT]); break;
    case 0x2A: alg_swl(c, ea, r[RT]); break;
    case 0x2B: alg_wr32(c, ea, r[RT]); break;
    case 0x2E: alg_swr(c, ea, r[RT]); break;
    case 0x2F: break;                                                                   /* cache */
    case 0x31: { uint32_t v = alg_rd32(c, ea); if (!c->stop) c->fpr.u[RT] = v; break; } /* lwc1 */
    case 0x38: alg_wr32(c, ea, r[RT]); if (!c->stop) r[RT] = 1; break;                  /* sc: always succeeds (one CPU) */
    case 0x39: alg_wr32(c, ea, c->fpr.u[RT]); break;                                    /* swc1 */
    case 0x12:                                                                          /* COP2: VFPU moves, branches */
        if (RS == 3 || RS == 7) alg_vfpu_move(c, inst);
        else if (RS == 8) {                                                             /* bvf bvt bvfl bvtl */
            uint32_t cc = (c->vctl[3] >> ((inst >> 18) & 7)) & 1;
            branch(c, cc == ((inst >> 16) & 1), inst, (inst >> 17) & 1);
        } else stop(c, ALG_STOP_VFPU, inst);
        break;
    case 0x18: case 0x19: case 0x1B: case 0x32: case 0x34: case 0x35: case 0x36:
    case 0x37: case 0x3A: case 0x3C: case 0x3D: case 0x3E: case 0x3F:
        alg_vfpu(c, inst);
        break;
    default: stop(c, ALG_STOP_UNKNOWN, inst); break;
    }
    r[0] = 0;
    if (c->stop) {
        /* a syscall completes (the machine handles it and resumes after it); anything else
           stops before the instruction took effect */
        if (c->stop != ALG_STOP_SYSCALL) return;
    }
    c->steps++;
    c->pc = c->npc;
    c->npc = c->next_npc;
}

/* Native code where it covers the pc (entered only at a block start with npc = pc + 4, so never in
   the middle of a delay slot), the interpreter elsewhere and wherever native code made no progress
   (a block that doesn't fit the budget, an instruction it hands back). */
alg_stop alg_run(alg_cpu *c, uint64_t max_steps)
{
    uint64_t end = c->steps + max_steps;
    uint32_t last = c->pc;
    c->step_end = end;
    while (!c->stop) {
        if (c->steps >= end) { c->stop = ALG_STOP_STEPS; break; }
        if (c->native) {
            uint32_t i = (c->pc - c->native_base) >> 2;
            alg_native_fn fn = !(c->pc & 3) && i < c->native_count && c->npc == c->pc + 4 ? c->native[i] : NULL;
            if (fn) {
                uint64_t before = c->steps;
                fn(c);
                c->native_steps += c->steps - before;
                last = c->pc;   /* native code left here: if nothing covers it, it's a hint */
                if (c->steps != before || c->stop) continue;
            } else if (c->on_interp && c->pc != last + 4) {
                c->on_interp(c, c->pc);
            }
        }
        last = c->pc;
        alg_step(c);
    }
    return c->stop;
}

void alg_reset(alg_cpu *c, uint32_t pc)
{
    memset(c->r, 0, sizeof c->r);
    memset(&c->fpr, 0, sizeof c->fpr);
    alg_vfpu_reset(c);
    c->hi = c->lo = 0;
    c->fcr31 = 0;
    c->ic = 1;
    c->pc = pc;
    c->npc = pc + 4;
    c->stop = ALG_RUNNING;
    c->stop_arg = 0;
    c->steps = 0;
    c->ring_pos = 0;
    c->native_depth = 0;
}

const char *alg_stop_name(alg_stop s)
{
    static const char *const names[] = {"running", "step budget used up", "syscall", "break instruction",
                                        "unknown instruction", "VFPU instruction not written yet",
                                        "bad memory access", "unaligned memory access", "integer overflow trap",
                                        "trap instruction", "stopped by the machine"};
    return (unsigned)s < sizeof names / sizeof names[0] ? names[s] : "?";
}

