/* ELF header from the System V ABI (32-bit, little-endian, EM_MIPS = 8). PSP specifics are in
   PCUP/knowledge/psp.md: for a PRX, the first program header's p_paddr is the file offset of the
   module info (attributes u16, version u16, name[28], gp, then the export and import tables). */
#include "formats/psp_elf.h"

#include "core/fs.h"
#include "crypto/sha1.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_ELF (64u << 20)

static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }

static bool fail(char *err, size_t cap, const char *msg)
{
    if (err && cap) snprintf(err, cap, "%s", msg);
    return false;
}

bool psp_elf_sniff(const char *path)
{
    uint8_t b[4];
    FILE *f = fs_open(path, "rb");
    bool ok;
    if (!f) return false;
    ok = fread(b, 1, 4, f) == 4 && memcmp(b, "\x7f" "ELF", 4) == 0;
    fclose(f);
    return ok;
}

bool psp_container_sniff(const char *path)
{
    uint8_t b[4];
    FILE *f = fs_open(path, "rb");
    bool ok;
    if (!f) return false;
    ok = fread(b, 1, 4, f) == 4 && memcmp(b, "~PSP", 4) == 0;
    fclose(f);
    return ok;
}

bool psp_elf_prefix_sha1(const char *path, uint32_t n, char out[41])
{
    uint8_t dg[20], *buf = malloc(n ? n : 1);
    FILE *f = fs_open(path, "rb");
    bool ok = buf && f && fread(buf, 1, n, f) == n;
    if (f) fclose(f);
    if (ok) {
        sha1(buf, n, dg);
        sha1_hex(dg, out);
    }
    free(buf);
    return ok;
}

bool psp_elf_parse(const uint8_t *d, size_t n, psp_elf_info *out, char *err, size_t cap)
{
    uint32_t phoff;
    uint16_t phentsize;
    uint8_t dg[20];
    memset(out, 0, sizeof *out);
    if (n < 52 || memcmp(d, "\x7f" "ELF", 4) != 0) return fail(err, cap, "not an ELF file");
    if (d[4] != 1 || d[5] != 1) return fail(err, cap, "not a 32-bit little-endian ELF");
    if (le16(d + 18) != 8) return fail(err, cap, "not a MIPS ELF");
    out->size = (uint32_t)n;
    out->type = le16(d + 16);
    out->entry = le32(d + 24);
    phoff = le32(d + 28);
    phentsize = le16(d + 42);
    out->phnum = le16(d + 44);
    out->shnum = le16(d + 48);
    if (out->phnum == 0 || phentsize < 32 || phoff > n || (size_t)out->phnum * phentsize > n - phoff)
        return fail(err, cap, "damaged ELF: program headers outside the file");
    if (out->type == PSP_ELF_PRX) {
        uint32_t mi = le32(d + phoff + 12) & 0x7FFFFFFFu;   /* p_paddr */
        if (mi > n || n - mi < 52) return fail(err, cap, "damaged PRX: module info outside the file");
        out->mod_attr = le16(d + mi);
        out->mod_version = le16(d + mi + 2);
        memcpy(out->module_name, d + mi + 4, 28);
        out->module_name[28] = 0;
    }
    sha1(d, n, dg);
    sha1_hex(dg, out->sha1);
    return true;
}

bool psp_elf_identify(const char *path, psp_elf_info *out, char *err, size_t cap)
{
    int64_t size = fs_size(path);
    uint8_t *buf;
    FILE *f;
    bool ok;
    if (size < 0) return fail(err, cap, "cannot open the file");
    if ((uint64_t)size > MAX_ELF) return fail(err, cap, "too large for a PSP module");
    buf = malloc(size ? (size_t)size : 1);
    f = fs_open(path, "rb");
    if (!buf || !f || fread(buf, 1, (size_t)size, f) != (size_t)size) {
        free(buf);
        if (f) fclose(f);
        return fail(err, cap, "cannot read the file");
    }
    fclose(f);
    ok = psp_elf_parse(buf, (size_t)size, out, err, cap);
    free(buf);
    return ok;
}
