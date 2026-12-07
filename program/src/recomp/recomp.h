/* The recompiler, end to end: from the game's module as psp_load left it in guest memory (before
   it ran) to a library built by rw-tcc, and loading that library so alg_run runs its native code
   wherever it covers the pc. One folder per build of the game's code: <data>/recomp/<code hash>,
   holding the generated C (src/), the compiler's log, the library, hints.txt and built.ini
   (written last: a half-finished build is never taken for a finished one). */
#ifndef RW_RECOMP_RECOMP_H
#define RW_RECOMP_RECOMP_H

#include "machine/psp.h"
#include "recomp/codegen.h"

#include <stdbool.h>
#include <stddef.h>

/* Where the build folders go: dir instead of <data>/recomp (the CLI's --recomp-dir; NULL: back). */
void recomp_set_base(const char *dir);

/* The folder and the build id for the loaded game's code (hash of its code segment, with the
   generator's version in the build id). */
bool recomp_paths(const psp *p, char *dir, size_t dir_cap, char *build_id, size_t id_cap);

/* Generates and builds the library for p's module into dir. Must run before the game starts. */
bool recomp_build(const psp *p, const char *dir, cg_stats *st, char *msg, size_t cap);

/* True when dir holds a finished build for build_id. */
bool recomp_built(const char *dir, const char *build_id);

/* Loads a library (built for build_id) and turns native code on over [text, text + size) for *cp.
   The CPU moves into the library (rw_module.cpu, where the generated code reaches it at fixed
   addresses): *cp is copied there and *cp then points at it. One machine at a time per library. */
bool recomp_load_file(alg_cpu **cp, const char *lib, const char *build_id, uint32_t text, uint32_t size,
                      char *msg, size_t cap);
/* Loads the library in dir for p's module; records the functions that still run on the
   interpreter (recomp_save_hints). */
bool recomp_load(psp *p, const char *dir, char *msg, size_t cap);
/* Turns native code off for c (frees its table; the library stays loaded, and c with it, and a
   library's CPU is free for another machine again). */
void recomp_unload(alg_cpu *c);

/* Merges this session's interpreted entry points into <dir>/hints.txt (the next build adds them
   as functions). Returns how many were new. */
int recomp_save_hints(const char *dir);
size_t recomp_hint_count(const char *dir);

#endif
