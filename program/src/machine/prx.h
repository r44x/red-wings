/* Loading a PSP relocatable module (PRX), the decrypted EBOOT.BIN, into guest memory: segments,
   relocations, module info, exports and imports. Format facts as the game shows them are in
   PCUP/knowledge/psp.md ("Decrypted EBOOT.BIN"). */
#ifndef RW_MACHINE_PRX_H
#define RW_MACHINE_PRX_H

#include "cpu/allegrex.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PRX_MAX_IMPORTS 1024
#define PRX_MAX_SEGS 8

typedef struct {
    char lib[32];             /* "ThreadManForUser" */
    uint32_t nid;
    uint32_t stub;            /* guest address of the stub (jr ra; syscall n) */
} prx_import;

typedef struct {
    uint32_t base;            /* where segment 0 was loaded */
    uint32_t seg_addr[PRX_MAX_SEGS], seg_size[PRX_MAX_SEGS];
    int nseg;
    uint32_t end;             /* the first address after the module (bss included) */
    char name[29];
    uint16_t attr, version;
    uint32_t gp, module_info;
    uint32_t module_start;    /* exported NID 0xD632ACDB, else the ELF entry */
    uint32_t start_param;     /* exported variable 0x0F7C276C: the first thread's priority, stack, attr (0 if none) */
    uint32_t relocs, relocs_by_type[16];
    prx_import imports[PRX_MAX_IMPORTS];
    int nimports;
    int nlibs;
} prx_module;

/* syscall code of import i (the stub's syscall); codes below PRX_SYSCALL_BASE are the machine's. */
#define PRX_SYSCALL_BASE 0x1000u

/* Loads the ELF at base into the CPU's mapped memory and patches every import stub to
   "jr ra; syscall PRX_SYSCALL_BASE + i". */
bool prx_load(alg_cpu *c, const uint8_t *elf, size_t n, uint32_t base, prx_module *m, char *err, size_t cap);

#endif
