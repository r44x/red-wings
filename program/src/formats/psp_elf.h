/* The user's decrypted EBOOT.BIN: a plain ELF (a PSP relocatable module, PRX). Phase 1 only
   recognises it (header, module info, SHA-1); loading comes in phase 2. Red-Wings never decrypts:
   the user provides this file. */
#ifndef RW_FORMATS_PSP_ELF_H
#define RW_FORMATS_PSP_ELF_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PSP_ELF_PRX 0xFFA0u   /* e_type of a relocatable PSP module */

typedef struct {
    uint32_t size;
    uint16_t type;            /* 2 executable, 0xFFA0 PRX */
    uint32_t entry;
    uint16_t phnum, shnum;
    uint16_t mod_attr, mod_version;
    char module_name[29];     /* from the module info ("MYTHREAD-MAIN") */
    char sha1[41];
} psp_elf_info;

/* Starts with \x7FELF. */
bool psp_elf_sniff(const char *path);
/* Checks it is a 32-bit little-endian MIPS ELF and reads its module info. */
bool psp_elf_parse(const uint8_t *data, size_t n, psp_elf_info *out, char *err, size_t cap);
bool psp_elf_identify(const char *path, psp_elf_info *out, char *err, size_t cap);

#endif
