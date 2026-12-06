/* The PSP's CPU, Allegrex: MIPS32 (little-endian) with Allegrex additions, the FPU (single
   precision) and the VFPU (128 floats, cpu/vfpu.c; instructions not written yet stop the run with
   their word). Written from the MIPS32 architecture manuals and public Allegrex
   documentation (PCUP/CLEAN_ROOM.md); facts in PCUP/knowledge/psp.md. */
#ifndef RW_CPU_ALLEGREX_H
#define RW_CPU_ALLEGREX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ALG_PAGE_BITS 16
#define ALG_PAGES (0x20000000u >> ALG_PAGE_BITS)   /* addresses are taken modulo 512 MiB (mirrors) */

/* Why the CPU stopped (alg_cpu.stop). */
typedef enum {
    ALG_RUNNING = 0,
    ALG_STOP_STEPS,        /* the step budget ran out */
    ALG_STOP_SYSCALL,      /* a syscall the machine must handle: code in stop_arg */
    ALG_STOP_BREAK,        /* break instruction */
    ALG_STOP_UNKNOWN,      /* an instruction the interpreter doesn't know */
    ALG_STOP_VFPU,         /* a VFPU instruction not written yet: word in stop_arg */
    ALG_STOP_FAULT,        /* bad memory access: address in stop_arg */
    ALG_STOP_UNALIGNED,    /* unaligned load/store: address in stop_arg */
    ALG_STOP_OVERFLOW,     /* add/addi/sub overflow trap */
    ALG_STOP_TRAP,         /* teq/tne... */
    ALG_STOP_HOST,         /* the machine asked to stop */
} alg_stop;

typedef struct alg_cpu alg_cpu;
/* A recompiled function (recomp/): entered with pc at one of its block starts and npc = pc + 4;
   returns when it can't go on natively, with the state exactly as the interpreter leaves it. */
typedef void (*alg_native_fn)(alg_cpu *c);

struct alg_cpu {
    uint32_t r[32];
    uint32_t pc, npc, next_npc;   /* npc: the instruction after pc (a branch's delay slot) */
    uint32_t hi, lo;
    union { float f[32]; uint32_t u[32]; } fpr;
    uint32_t fcr31;               /* FPU control/status: bit 23 condition, bits 0-1 rounding */
    uint32_t ic;                  /* interrupt control (mfic / mtic) */
    float v[128];                 /* VFPU registers */
    uint32_t vctl[16];            /* VFPU control: prefixes (0-2), condition (3), ... */

    uint8_t *page[ALG_PAGES];     /* host memory per 64 KiB page, NULL if unmapped */
    alg_stop stop;
    uint32_t stop_arg;
    uint32_t stop_pc;             /* the instruction that stopped */
    uint64_t steps;

    uint32_t ring[64];            /* the last instructions' addresses, for reports */
    unsigned ring_pos;

    /* recompiled code (recomp/): alg_run enters it wherever it covers the pc */
    uint64_t step_end;            /* alg_run's budget: a native block that doesn't fit stops before it */
    alg_native_fn *native;        /* per word of [native_base, native_base + 4 * native_count), or NULL */
    uint32_t native_base, native_count;
    int native_depth;             /* nested native calls (bounded: the host stack) */
    uint64_t native_steps;        /* instructions run by native code (single_steps included) */
    uint64_t single_steps;        /* of which handed to the interpreter one at a time */
    void (*on_interp)(alg_cpu *c, uint32_t pc);   /* the interpreter took over at pc after a jump (hints) */
};

void alg_reset(alg_cpu *c, uint32_t pc);
/* Runs until stop is set or max_steps instructions ran. Returns the stop reason. */
alg_stop alg_run(alg_cpu *c, uint64_t max_steps);
/* Executes one instruction. */
void alg_step(alg_cpu *c);

/* VFPU (cpu/vfpu.c): every VFPU opcode but COP2 branches; mfv/mtv/mfvc/mtvc; state reset. */
void alg_vfpu(alg_cpu *c, uint32_t inst);
void alg_vfpu_move(alg_cpu *c, uint32_t inst);
void alg_vfpu_reset(alg_cpu *c);

const char *alg_stop_name(alg_stop s);
/* One instruction as text ("addiu sp, sp, -16"). */
void alg_disasm(uint32_t inst, uint32_t pc, char *out, size_t cap);
extern const char *const alg_reg_names[32];

#endif
