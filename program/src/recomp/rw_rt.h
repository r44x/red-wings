/* The interface between the program and a recompiled module (a .dll / .so built by rw-tcc from
   the C recomp/codegen.c writes). Copied next to rw-tcc (tcc/rw/) with cpu/allegrex.h and
   cpu/allegrex_ops.h, the semantics the interpreter uses too, so the two can't disagree. Modules
   link no C library: what they need of one comes through rw_rt.
   Bump RW_MODULE_ABI whenever this interface, alg_cpu's layout or the generated code's conventions
   change: modules built for another ABI are refused (and rebuilt). */
#ifndef RW_RECOMP_RW_RT_H
#define RW_RECOMP_RW_RT_H

#ifdef RW_GENERATED   /* generated code: the headers sit together in tcc/rw */
#include "allegrex.h"
#else
#include "cpu/allegrex.h"
#endif

#define RW_MODULE_ABI 4

typedef struct {
    uint32_t abi;                              /* RW_MODULE_ABI the program was built with */
    void (*step)(alg_cpu *c);                  /* the interpreter, one instruction (alg_step) */
    void (*vfpu)(alg_cpu *c, uint32_t inst);   /* the VFPU's semantics (alg_vfpu, alg_vfpu_move), */
    void (*vfpu_move)(alg_cpu *c, uint32_t inst);   /* called by the generated code in place */
    /* the program's C library, as the interpreter calls it */
    double (*f_nearbyint)(double);
    double (*f_trunc)(double);
    double (*f_ceil)(double);
    double (*f_floor)(double);
    float (*f_sqrtf)(float);
    /* a known routine (recomp/known.h) at c->pc: run natively and returned from (1), or not (0) */
    int (*known)(alg_cpu *c, int id, uint32_t param);
} rw_rt;

typedef struct {
    uint32_t pc;                               /* an address the function can be entered at */
    alg_native_fn fn;
} rw_entry;

typedef struct {
    uint32_t abi;                              /* RW_MODULE_ABI */
    const char *build_id;                      /* what it was generated from (see recomp.c) */
    uint32_t count;
    const rw_entry *entries;                   /* sorted by pc */
    alg_cpu *cpu;                              /* the CPU the generated code works on (rw_cpu): the
                                                  program moves its machine's CPU here on loading */
} rw_module;

/* Each module exports: const rw_module *rw_module_main(const rw_rt *rt). */
typedef const rw_module *(*rw_module_fn)(const rw_rt *rt);

#endif
