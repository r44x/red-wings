/* Known routines: a few of the game's own C library routines, recognised by their instruction words,
   run natively in place of their generated code (recomp/codegen.c calls known_run at their entry).
   The generated code keeps every guest register in memory (TinyCC allocates no registers), about
   2 ns an instruction, and these routines run hundreds of thousands of times as a battle starts (the
   game looks its resources up by name and hashes them). Each native version leaves exactly what the
   game's code would: every register, every byte written (the stack included) and the instruction
   count; and it runs only when the whole call fits in the time slice, so the emulated timing and
   every picture stay the same. */
#ifndef RW_RECOMP_KNOWN_H
#define RW_RECOMP_KNOWN_H

#include "cpu/allegrex.h"

#include <stddef.h>
#include <stdint.h>

enum { KNOWN_NONE, KNOWN_STRLEN, KNOWN_STRCASECMP, KNOWN_SHA256_BLOCK, KNOWN_MEMCPY, KNOWN_MEMCPY_LOOP, KNOWN_COUNT };

/* The known routine whose code starts at w[0] (n words readable there), or KNOWN_NONE; *param is what
   the routine's code holds that differs between versions (a table's address). */
int known_match(const uint32_t *w, size_t n, uint32_t *param);

const char *known_name(int id);

/* A second place routine id can be entered natively at (a loop it was stopped in, at the end of a time
   slice): its id, *off its offset from the routine's entry; or KNOWN_NONE. */
int known_resume(int id, uint32_t *off);

/* Runs routine id at c->pc (its entry) as the game's code would and returns to the caller (pc = ra),
   when the whole call fits in the step budget and every access is to mapped, aligned memory; false
   otherwise (nothing changed: the generated code runs). memcpy, whose copies can be longer than a time
   slice, also stops where the generated code would (the loop's head) and is resumed there. RW_KNOWN_CHECK=1 runs the generated code too
   on every call (it must be c->native's) and logs any difference. */
bool known_run(alg_cpu *c, int id, uint32_t param);

#endif
