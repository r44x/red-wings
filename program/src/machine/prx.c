/* PRX loader. ELF layout from the System V ABI and its MIPS supplement (R_MIPS_32/26/HI16/LO16);
   the PSP's own parts (relocation program header 0x700000A0 with segment numbers in r_info,
   module info, export and import tables) as the game shows them: PCUP/knowledge/psp.md. */
#include "machine/prx.h"

#include "core/log.h"
#include "cpu/allegrex_ops.h"

#include <stdio.h>
#include <string.h>

#define PT_LOAD 1u
#define PT_PRXRELOC 0x700000A0u
#define NID_MODULE_START 0xD632ACDBu
#define NID_START_THREAD_PARAM 0x0F7C276Cu

static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }

static bool fail(char *err, size_t cap, const char *msg, uint32_t v)
{
    if (err && cap) snprintf(err, cap, msg, (unsigned)v);
    return false;
}

/* Copies host bytes into guest memory (any length, across pages); false if unmapped. */
static bool guest_write(alg_cpu *c, uint32_t a, const uint8_t *src, uint32_t n)
{
    while (n) {
        uint32_t chunk = 0x10000u - (a & 0xFFFFu);
        uint8_t *p;
        if (chunk > n) chunk = n;
        p = alg_host(c, a, chunk);
        if (!p) return false;
        if (src) memcpy(p, src, chunk), src += chunk;
        else memset(p, 0, chunk);
        a += chunk;
        n -= chunk;
    }
    return true;
}

static void guest_str(alg_cpu *c, uint32_t a, char *out, size_t cap)
{
    size_t i = 0;
    while (i + 1 < cap) {
        uint8_t *p = alg_host(c, a + (uint32_t)i, 1);
        if (!p || !*p) break;
        out[i++] = (char)*p;
    }
    out[i] = 0;
}

/* Table pointers in the module info are relocated by the relocations; an older linker's
   unrelocated value is still made absolute. */
static uint32_t abs_addr(const prx_module *m, uint32_t v) { return v && v < m->base ? v + m->base : v; }

static bool relocate(alg_cpu *c, prx_module *m, const uint8_t *r, uint32_t count, uint32_t phnum, char *err, size_t cap)
{
    uint32_t hi[64], nhi = 0, orphans = 0;
    for (uint32_t i = 0; i < count; i++, r += 8) {
        uint32_t off = le32(r), info = le32(r + 4);
        uint32_t type = info & 0xFF, ofs_seg = (info >> 8) & 0xFF, addr_seg = (info >> 16) & 0xFF;
        uint32_t a, w, rel;
        if (ofs_seg >= phnum || addr_seg >= phnum || ofs_seg >= PRX_MAX_SEGS || addr_seg >= PRX_MAX_SEGS)
            return fail(err, cap, "relocation %u names a segment that doesn't exist", i);
        a = m->seg_addr[ofs_seg] + off;
        rel = m->seg_addr[addr_seg];
        m->relocs++;
        m->relocs_by_type[type & 15]++;
        if (type == 0) continue;
        w = alg_rd32(c, a);
        if (c->stop) return fail(err, cap, "relocation %u points outside the module", i);
        switch (type) {
        case 2: w += rel; break;                                                      /* R_MIPS_32 */
        case 4: w = (w & 0xFC000000u) | ((((w & 0x03FFFFFFu) << 2) + rel) >> 2 & 0x03FFFFFFu); break;
        case 5:                                                                       /* R_MIPS_HI16: waits for its LO16 */
            if (nhi == sizeof hi / sizeof hi[0]) return fail(err, cap, "more than 64 HI16 relocations in a row at %u", i);
            hi[nhi++] = a;
            continue;
        case 6: {                                                                     /* R_MIPS_LO16 */
            int32_t lo = (int16_t)(w & 0xFFFF);
            for (uint32_t k = 0; k < nhi; k++) {
                uint32_t hw = alg_rd32(c, hi[k]);
                uint32_t full = (hw << 16) + (uint32_t)lo + rel;
                alg_wr32(c, hi[k], (hw & 0xFFFF0000u) | ((full + 0x8000u) >> 16 & 0xFFFFu));
            }
            nhi = 0;
            w = (w & 0xFFFF0000u) | ((w + rel) & 0xFFFFu);
            break;
        }
        default:
            return fail(err, cap, "relocation type %u not known yet", type);
        }
        alg_wr32(c, a, w);
    }
    orphans = nhi;
    if (orphans) LOGW(SUB_MACHINE, "%u HI16 relocations without a LO16 at the end", (unsigned)orphans);
    return true;
}

static void read_exports(alg_cpu *c, prx_module *m, uint32_t top, uint32_t end)
{
    while (top && top < end) {
        uint32_t len = alg_rd8(c, top + 8), vcount = alg_rd8(c, top + 9), fcount = alg_rd16(c, top + 10);
        uint32_t table = abs_addr(m, alg_rd32(c, top + 12)), total = vcount + fcount;
        for (uint32_t k = 0; k < total && !c->stop; k++) {
            uint32_t nid = alg_rd32(c, table + 4 * k), val = abs_addr(m, alg_rd32(c, table + 4 * (total + k)));
            if (nid == NID_MODULE_START) m->module_start = val;
            if (nid == NID_START_THREAD_PARAM) m->start_param = val;
        }
        if (len < 4 || c->stop) break;
        top += len * 4;
    }
}

static bool read_imports(alg_cpu *c, prx_module *m, uint32_t top, uint32_t end, char *err, size_t cap)
{
    while (top && top < end) {
        char lib[32];
        uint32_t len = alg_rd8(c, top + 8), vcount = alg_rd8(c, top + 9), fcount = alg_rd16(c, top + 10);
        uint32_t nids = abs_addr(m, alg_rd32(c, top + 12)), stubs = abs_addr(m, alg_rd32(c, top + 16));
        guest_str(c, abs_addr(m, alg_rd32(c, top)), lib, sizeof lib);
        if (c->stop || len < 5) return fail(err, cap, "damaged import table at 0x%08X", top);
        if (vcount) LOGW(SUB_MACHINE, "%s imports %u variables (not handled yet)", lib, (unsigned)vcount);
        for (uint32_t k = 0; k < fcount; k++) {
            prx_import *im;
            uint32_t code;
            if (m->nimports == PRX_MAX_IMPORTS) return fail(err, cap, "more than %u imported functions", PRX_MAX_IMPORTS);
            im = &m->imports[m->nimports];
            snprintf(im->lib, sizeof im->lib, "%s", lib);
            im->nid = alg_rd32(c, nids + 4 * k);
            im->stub = stubs + 8 * k;
            code = PRX_SYSCALL_BASE + (uint32_t)m->nimports;
            alg_wr32(c, im->stub, 0x03E00008u);              /* jr ra */
            alg_wr32(c, im->stub + 4, code << 6 | 0x0Cu);   /* syscall code (in the delay slot) */
            if (c->stop) return fail(err, cap, "import stub outside the module at 0x%08X", im->stub);
            m->nimports++;
        }
        m->nlibs++;
        top += len * 4;
    }
    return true;
}

bool prx_load(alg_cpu *c, const uint8_t *d, size_t n, uint32_t base, prx_module *m, char *err, size_t cap)
{
    uint32_t phoff, phnum, phent, mi_off = 0, mi;
    const uint8_t *ph;
    memset(m, 0, sizeof *m);
    m->base = base;
    if (n < 52 || memcmp(d, "\x7f" "ELF", 4) != 0 || le16(d + 18) != 8) return fail(err, cap, "not a MIPS ELF%.0u", 0);
    phoff = le32(d + 28);
    phent = le16(d + 42);
    phnum = le16(d + 44);
    if (phent < 32 || phnum == 0 || phoff > n || (size_t)phnum * phent > n - phoff)
        return fail(err, cap, "damaged ELF: program headers outside the file%.0u", 0);
    if (phnum > PRX_MAX_SEGS) return fail(err, cap, "%u program headers (at most 8 handled)", phnum);
    c->stop = ALG_RUNNING;

    /* segments, at base + p_vaddr */
    for (uint32_t i = 0; i < phnum; i++) {
        ph = d + phoff + i * phent;
        if (le32(ph) != PT_LOAD) continue;
        uint32_t off = le32(ph + 4), vaddr = le32(ph + 8), filesz = le32(ph + 16), memsz = le32(ph + 20);
        if (off > n || filesz > n - off || filesz > memsz) return fail(err, cap, "segment %u outside the file", i);
        m->seg_addr[i] = base + vaddr;
        m->seg_size[i] = memsz;
        if (!guest_write(c, base + vaddr, d + off, filesz) || !guest_write(c, base + vaddr + filesz, NULL, memsz - filesz))
            return fail(err, cap, "segment %u doesn't fit in memory", i);
        if (base + vaddr + memsz > m->end) m->end = base + vaddr + memsz;
        if (i == 0) mi_off = le32(ph + 12) - off + vaddr;   /* p_paddr is the module info's file offset */
        m->nseg = (int)i + 1;
    }
    if (!m->nseg) return fail(err, cap, "no loadable segment%.0u", 0);

    /* relocations */
    for (uint32_t i = 0; i < phnum; i++) {
        ph = d + phoff + i * phent;
        if (le32(ph) == PT_PRXRELOC) {
            uint32_t off = le32(ph + 4), sz = le32(ph + 16);
            if (off > n || sz > n - off) return fail(err, cap, "relocations %u outside the file", i);
            if (!relocate(c, m, d + off, sz / 8, phnum, err, cap)) return false;
        } else if (le32(ph) > PT_PRXRELOC && le32(ph) < 0x700000B0u) {
            return fail(err, cap, "relocation format 0x%08X not known yet", le32(ph));
        }
    }

    /* module info: attr, version, name[28], gp, exports, imports */
    mi = base + mi_off;
    m->module_info = mi;
    m->attr = (uint16_t)alg_rd16(c, mi);
    m->version = (uint16_t)alg_rd16(c, mi + 2);
    for (int k = 0; k < 28; k++) m->name[k] = (char)alg_rd8(c, mi + 4 + (uint32_t)k);
    m->name[28] = 0;
    m->gp = abs_addr(m, alg_rd32(c, mi + 32));
    if (c->stop) return fail(err, cap, "module info outside the module (0x%08X)", mi);
    m->module_start = base + le32(d + 24);
    read_exports(c, m, abs_addr(m, alg_rd32(c, mi + 36)), abs_addr(m, alg_rd32(c, mi + 40)));
    if (!read_imports(c, m, abs_addr(m, alg_rd32(c, mi + 44)), abs_addr(m, alg_rd32(c, mi + 48)), err, cap)) return false;
    c->stop = ALG_RUNNING;
    LOGI(SUB_MACHINE, "%s at 0x%08X-0x%08X: %u relocations, %d imports from %d libraries, module_start 0x%08X",
         m->name, base, m->end, (unsigned)m->relocs, m->nimports, m->nlibs, m->module_start);
    return true;
}
