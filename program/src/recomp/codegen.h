/* The Allegrex recompiler's analysis and code generator: finds the code reachable from a set of
   entries in guest memory and writes it as C for rw-tcc (one C function per guest function,
   entered at any of its block starts). */
#ifndef RW_RECOMP_CODEGEN_H
#define RW_RECOMP_CODEGEN_H

#include "cpu/allegrex.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Bump whenever the analysis or the generated C changes: libraries carry it in their build id
   and are rebuilt. Also when a game fix (games/fixes.c) changes: the code it's made from is then
   another, and a version recompiled before would count as ready but run on the interpreter. */
#define RW_CODEGEN_VERSION 9

typedef struct {
    const char *build_id;       /* recorded in the module, checked when it's loaded */
    uint32_t text, text_size;    /* where code may be, in guest memory (read through the CPU's pages) */
    uint32_t data, data_size;    /* scanned for pointers into the code (function tables, callbacks) */
    const uint32_t *entries;     /* known function entries (module_start, import stubs) */
    size_t nentries;
    const uint32_t *hints;       /* where earlier runs entered the interpreter: inside a function's code a
                                    block start of it, else a function of its own */
    size_t nhints;
    int funcs_per_file;          /* 0: a default */
} cg_module;

typedef struct {
    int functions, files;
    uint64_t instructions;       /* emitted (code shared by functions counts once per function) */
    uint64_t native;             /* of which turned into C; the rest go to the interpreter one at a time */
    uint64_t entries;            /* addresses the module can be entered at */
    uint64_t pointer_entries;    /* functions found only through pointers in data or lui/addiu pairs */
} cg_stats;

/* Writes <out_dir>/rw_gen_<n>.c (the functions from 1, the table and the export in 0); files lists
   them (the caller frees each and the array). */
bool cg_generate(const alg_cpu *c, const cg_module *m, const char *out_dir, char ***files, int *nfiles,
                 cg_stats *st, char *msg, size_t cap);

#endif
