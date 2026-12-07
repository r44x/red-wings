/* The Allegrex interpreter on hand-assembled programs (encodings from the MIPS32 manuals and
   public Allegrex documentation), the disassembler, and the PRX loader on a hand-built module.
   No game data. */
#include "test.h"

#include "cpu/allegrex.h"
#include "cpu/allegrex_ops.h"
#include "machine/prx.h"

#include <math.h>
#include <stdint.h>

enum { ZERO = 0, V0 = 2, A0 = 4, T0 = 8, T1, T2, T3, T4, T5, S0 = 16, SP = 29, RA = 31 };

#define CODE 0x08800000u
#define DATA 0x08801000u

static uint32_t I(uint32_t op, uint32_t rs, uint32_t rt, int32_t imm) { return op << 26 | rs << 21 | rt << 16 | ((uint32_t)imm & 0xFFFFu); }
static uint32_t R(uint32_t rs, uint32_t rt, uint32_t rd, uint32_t sa, uint32_t f) { return rs << 21 | rt << 16 | rd << 11 | sa << 6 | f; }
#define BRK 0x0000000Du
#define NOP 0u

static uint8_t mem[0x10000];
static alg_cpu cpu;

/* Runs prog at CODE until its break; returns the stop reason. */
static alg_stop run(const uint32_t *prog, size_t n)
{
    memset(&cpu, 0, sizeof cpu);
    memset(mem, 0, sizeof mem);
    cpu.page[(CODE & 0x1FFFFFFFu) >> ALG_PAGE_BITS] = mem;
    for (size_t i = 0; i < n; i++) {
        uint8_t *p = mem + 4 * i;
        p[0] = (uint8_t)prog[i]; p[1] = (uint8_t)(prog[i] >> 8); p[2] = (uint8_t)(prog[i] >> 16); p[3] = (uint8_t)(prog[i] >> 24);
    }
    alg_reset(&cpu, CODE);
    return alg_run(&cpu, 1000);
}
#define RUN(...) do { const uint32_t prog_[] = {__VA_ARGS__}; run(prog_, sizeof prog_ / 4); } while (0)

static void test_alu(void)
{
    RUN(I(0x0F, 0, T0, 0x1234), I(0x0D, T0, T0, 0x5678),          /* lui; ori */
        I(0x09, ZERO, T1, -5),                                   /* addiu t1, zero, -5 */
        R(0, T1, T2, 1, 0x03),                                   /* sra t2, t1, 1 */
        R(0, T1, T3, 28, 0x02),                                  /* srl t3, t1, 28 */
        R(1, T0, T4, 8, 0x02),                                   /* rotr t4, t0, 8 */
        R(T1, T0, T5, 0, 0x2A),                                  /* slt t5, t1, t0 */
        R(T1, T0, S0, 0, 0x2B),                                  /* sltu s0, t1, t0 */
        BRK);
    CHECK(cpu.stop == ALG_STOP_BREAK);
    CHECK(cpu.r[T0] == 0x12345678u);
    CHECK(cpu.r[T1] == 0xFFFFFFFBu);
    CHECK(cpu.r[T2] == 0xFFFFFFFDu);
    CHECK(cpu.r[T3] == 0xFu);
    CHECK(cpu.r[T4] == 0x78123456u);
    CHECK(cpu.r[T5] == 1 && cpu.r[S0] == 0);
    CHECK(cpu.steps == 8 && cpu.stop_pc == CODE + 32);
}

static void test_allegrex(void)
{
    RUN(I(0x0F, 0, T0, 0x8012), I(0x0D, T0, T0, 0x34F0),          /* t0 = 0x801234F0 */
        R(T0, 0, T1, 0, 0x16),                                   /* clz t1, t0 */
        R(T0, 0, T2, 0, 0x17),                                   /* clo t2, t0 */
        R(T0, ZERO, T3, 0, 0x2C),                                /* max t3, t0, zero */
        R(T0, ZERO, T4, 0, 0x2D),                                /* min t4, t0, zero */
        0x1F << 26 | T0 << 21 | T5 << 16 | (8 - 1) << 11 | 4 << 6 | 0x00,          /* ext t5, t0, 4, 8 -> 0x4F */
        I(0x09, ZERO, S0, -1),
        0x1Fu << 26 | ZERO << 21 | S0 << 16 | (4 + 8 - 1) << 11 | 4 << 6 | 0x04,   /* ins s0, zero, 4, 8 */
        0x1Fu << 26 | T0 << 16 | 17 << 11 | 0x10 << 6 | 0x20,                      /* seb s1, t0 */
        0x1Fu << 26 | T0 << 16 | 18 << 11 | 0x18 << 6 | 0x20,                      /* seh s2, t0 */
        0x1Fu << 26 | T0 << 16 | 19 << 11 | 0x02 << 6 | 0x20,                      /* wsbh s3, t0 */
        0x1Fu << 26 | T0 << 16 | 20 << 11 | 0x03 << 6 | 0x20,                      /* wsbw s4, t0 */
        0x1Fu << 26 | T0 << 16 | 21 << 11 | 0x14 << 6 | 0x20,                      /* bitrev s5, t0 */
        R(T0, ZERO, 22, 0, 0x0A),                                /* movz s6, t0, zero (moves) */
        R(T0, ZERO, 23, 0, 0x0B),                                /* movn s7, t0, zero (doesn't) */
        BRK);
    CHECK(cpu.stop == ALG_STOP_BREAK);
    CHECK(cpu.r[T1] == 0 && cpu.r[T2] == 1);
    CHECK(cpu.r[T3] == 0 && cpu.r[T4] == 0x801234F0u);
    CHECK(cpu.r[T5] == 0x4Fu);
    CHECK(cpu.r[S0] == 0xFFFFF00Fu);
    CHECK(cpu.r[17] == 0xFFFFFFF0u && cpu.r[18] == 0x000034F0u);
    CHECK(cpu.r[19] == 0x1280F034u && cpu.r[20] == 0xF0341280u);
    CHECK(cpu.r[21] == 0x0F2C4801u);
    CHECK(cpu.r[22] == 0x801234F0u && cpu.r[23] == 0);
}

static void test_muldiv(void)
{
    RUN(I(0x09, ZERO, T0, -3), I(0x09, ZERO, T1, 7),
        R(T0, T1, 0, 0, 0x18),                                   /* mult: -21 */
        R(0, 0, T2, 0, 0x10), R(0, 0, T3, 0, 0x12),              /* mfhi, mflo */
        R(T1, T1, 0, 0, 0x1C),                                   /* madd 7*7: -21 + 49 = 28 */
        R(0, 0, T4, 0, 0x12),
        R(T0, T1, 0, 0, 0x19),                                   /* multu */
        R(0, 0, T5, 0, 0x10),
        R(T0, T1, 0, 0, 0x1A),                                   /* div -3/7: 0 rem -3 */
        R(0, 0, 16, 0, 0x12), R(0, 0, 17, 0, 0x10),
        R(T1, ZERO, 0, 0, 0x1B),                                 /* divu by zero */
        R(0, 0, 18, 0, 0x12), R(0, 0, 19, 0, 0x10),
        BRK);
    CHECK(cpu.r[T2] == 0xFFFFFFFFu && cpu.r[T3] == (uint32_t)-21);
    CHECK(cpu.r[T4] == 28);
    CHECK(cpu.r[T5] == 6);   /* 0xFFFFFFFD * 7 = 6 * 2^32 + ... */
    CHECK(cpu.r[16] == 0 && cpu.r[17] == (uint32_t)-3);
    CHECK(cpu.r[18] == 0xFFFFFFFFu && cpu.r[19] == 7);
}

static void test_branches(void)
{
    /* beq taken: the delay slot runs, the next instruction doesn't */
    RUN(I(0x04, ZERO, ZERO, 2), I(0x09, ZERO, T0, 1), I(0x09, ZERO, T1, 1), I(0x09, ZERO, T2, 1), BRK);
    CHECK(cpu.r[T0] == 1 && cpu.r[T1] == 0 && cpu.r[T2] == 1);
    /* bnel not taken: the delay slot is skipped */
    RUN(I(0x15, ZERO, ZERO, 2), I(0x09, ZERO, T0, 1), I(0x09, ZERO, T1, 1), BRK);
    CHECK(cpu.r[T0] == 0 && cpu.r[T1] == 1);
    /* jal links pc + 8; jr ra comes back */
    RUN(0x03u << 26 | ((CODE + 16) >> 2 & 0x03FFFFFFu), NOP, I(0x09, ZERO, T1, 2), BRK,
        R(RA, 0, 0, 0, 0x08), I(0x09, ZERO, T0, 1));
    CHECK(cpu.r[RA] == CODE + 8);
    CHECK(cpu.r[T0] == 1 && cpu.r[T1] == 2 && cpu.stop == ALG_STOP_BREAK && cpu.stop_pc == CODE + 12);
    /* bltzal links even when not taken */
    RUN(I(0x01, ZERO, 0x10, 5), NOP, BRK);
    CHECK(cpu.r[RA] == CODE + 8 && cpu.stop_pc == CODE + 8);
}

static void test_memory(void)
{
    static const uint8_t bytes[8] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};
    uint32_t prog[] = {
        I(0x0F, 0, S0, DATA >> 16), I(0x0D, S0, S0, DATA & 0xFFFF),
        I(0x22 + 4, S0, T0, 1), I(0x22, S0, T0, 4),             /* lwr t0, 1(s0); lwl t0, 4(s0) */
        I(0x20, S0, T1, 7), I(0x24, S0, T2, 7),                 /* lb, lbu */
        I(0x21, S0, T3, 6),                                     /* lh */
        I(0x0F, 0, T4, 0xAABB), I(0x0D, T4, T4, 0xCCDD),
        I(0x2E, S0, T4, 9), I(0x2A, S0, T4, 12),                /* swr t4, 9(s0); swl t4, 12(s0) */
        I(0x23, S0, T5, 2),                                     /* lw from an unaligned address */
        BRK};
    memset(&cpu, 0, sizeof cpu);
    run(prog, sizeof prog / 4);   /* to map the page, then redo with the data in place */
    memcpy(mem + 0x1000, bytes, 8);
    memcpy(mem + 0x1008, bytes, 8);
    alg_reset(&cpu, CODE);
    alg_run(&cpu, 100);
    CHECK(cpu.r[T0] == 0x55443322u);
    CHECK(cpu.r[T1] == 0xFFFFFF88u && cpu.r[T2] == 0x88);
    CHECK(cpu.r[T3] == 0xFFFF8877u);
    CHECK(memcmp(mem + 0x1008, "\x11\xDD\xCC\xBB\xAA\x66\x77\x88", 8) == 0);
    CHECK(cpu.stop == ALG_STOP_UNALIGNED && cpu.stop_arg == DATA + 2 && cpu.stop_pc == CODE + 44);
    CHECK(cpu.r[T5] == 0);   /* the faulting load changed nothing */
    /* an unmapped address */
    RUN(I(0x0F, 0, S0, 0x0900), I(0x23, S0, T0, 0), BRK);
    CHECK(cpu.stop == ALG_STOP_FAULT && cpu.stop_arg == 0x09000000u);
}

static void test_fpu(void)
{
    RUN(I(0x0F, 0, T0, 0x3FC0),                                  /* 1.5f */
        0x11u << 26 | 4 << 21 | T0 << 16 | 0 << 11,              /* mtc1 t0, f0 */
        0x11u << 26 | 4 << 21 | T0 << 16 | 1 << 11,              /* mtc1 t0, f1 */
        0x11u << 26 | 0x10 << 21 | 1 << 16 | 0 << 11 | 2 << 6 | 0x00,   /* add.s f2, f0, f1 */
        0x11u << 26 | 0 << 21 | T1 << 16 | 2 << 11,              /* mfc1 t1, f2 */
        0x11u << 26 | 0x10 << 21 | 2 << 11 | 3 << 6 | 0x24,      /* cvt.w.s f3, f2 */
        0x11u << 26 | 0 << 21 | T2 << 16 | 3 << 11,              /* mfc1 t2, f3 */
        0x11u << 26 | 0x10 << 21 | 2 << 16 | 0 << 11 | 0x3C,     /* c.lt.s f0, f2 */
        0x11u << 26 | 8 << 21 | 1 << 16 | 2,                     /* bc1t +2 */
        NOP, I(0x09, ZERO, T3, 1), BRK);
    CHECK(cpu.r[T1] == 0x40400000u && cpu.r[T2] == 3 && cpu.r[T3] == 0);
    CHECK(alg_f2i(2.5f, 0) == 2 && alg_f2i(3.5f, 0) == 4 && alg_f2i(-2.5f, 1) == (uint32_t)-2);
    CHECK(alg_f2i(-2.5f, 3) == (uint32_t)-3 && alg_f2i(2.1f, 2) == 3 && alg_f2i(3e9f, 1) == 0x7FFFFFFFu);
}

static void test_stops(void)
{
    RUN(0x1234u << 6 | 0x0C, I(0x09, ZERO, T0, 1), BRK);            /* syscall 0x1234 */
    CHECK(cpu.stop == ALG_STOP_SYSCALL && cpu.stop_arg == 0x1234 && cpu.pc == CODE + 4);
    RUN(I(0x0F, 0, T0, 0x7FFF), I(0x0D, T0, T0, 0xFFFF), I(0x08, T0, T1, 1), BRK);   /* addi overflows */
    CHECK(cpu.stop == ALG_STOP_OVERFLOW && cpu.r[T1] == 0 && cpu.stop_pc == CODE + 8);
    RUN(0x61800000u, BRK);                                          /* a VFPU0 operation that doesn't exist */
    CHECK(cpu.stop == ALG_STOP_VFPU && cpu.stop_arg == 0x61800000u);
    RUN(R(ZERO, ZERO, 0, 0, 0x34), BRK);                            /* teq zero, zero */
    CHECK(cpu.stop == ALG_STOP_TRAP);
    RUN(0xFC000000u | 0x3Fu, BRK);
    CHECK(cpu.stop == ALG_STOP_VFPU);
    RUN(I(0x09, ZERO, ZERO, 5), BRK);                               /* zero stays zero */
    CHECK(cpu.r[ZERO] == 0);
}

static void test_disasm(void)
{
    char s[96];
    alg_disasm(I(0x09, SP, SP, -16), CODE, s, sizeof s);
    CHECK_STR(s, "addiu sp, sp, -16");
    alg_disasm(I(0x2B, SP, RA, 12), CODE, s, sizeof s);
    CHECK_STR(s, "sw ra, 12(sp)");
    alg_disasm(I(0x05, A0, ZERO, 3), CODE, s, sizeof s);
    CHECK_STR(s, "bne a0, zero, 0x08800010");
    alg_disasm(0x03u << 26 | (0x08804000u >> 2 & 0x03FFFFFFu), CODE, s, sizeof s);
    CHECK_STR(s, "jal 0x08804000");
    alg_disasm(0x03E00008u, CODE, s, sizeof s);
    CHECK_STR(s, "jr ra");
    alg_disasm(0x1000u << 6 | 0x0C, CODE, s, sizeof s);
    CHECK_STR(s, "syscall 0x1000");
    alg_disasm(0x1Fu << 26 | T0 << 21 | T5 << 16 | 7 << 11 | 4 << 6, CODE, s, sizeof s);
    CHECK_STR(s, "ext t5, t0, 4, 8");
    alg_disasm(0, CODE, s, sizeof s);
    CHECK_STR(s, "nop");
}

/* A hand-built PRX: one code segment, relocations of each type, module info, one export
   (module_start) and one import library with two functions. */
static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static void put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }

static void test_prx(void)
{
    static uint8_t elf[0x400];
    static uint8_t ram[0x20000];
    static prx_module m;
    const uint32_t base = 0x08804000u, seg_off = 0x100, mi = 0x80;   /* mi: vaddr of the module info */
    uint8_t *s = elf + seg_off;
    alg_cpu *c = &cpu;
    char err[128];
    memset(elf, 0, sizeof elf);
    memcpy(elf, "\x7f" "ELF\x01\x01\x01", 7);
    put16(elf + 16, 0xFFA0); put16(elf + 18, 8); put32(elf + 24, 0x10);
    put32(elf + 28, 52); put16(elf + 42, 32); put16(elf + 44, 2);
    /* PH0: load 0x200 bytes at vaddr 0, p_paddr = file offset of the module info */
    put32(elf + 52, 1); put32(elf + 56, seg_off); put32(elf + 60, 0); put32(elf + 64, seg_off + mi);
    put32(elf + 68, 0x200); put32(elf + 72, 0x240);
    /* PH1: relocations */
    put32(elf + 84, 0x700000A0u); put32(elf + 88, 0x340); put32(elf + 100, 5 * 8);
    /* code at 0: lui/addiu pair (HI16, HI16, LO16), a jal (26), a word (32) */
    put32(s + 0x00, I(0x0F, 0, T0, 0x0000)); put32(s + 0x04, I(0x0F, 0, T1, 0x0000));
    put32(s + 0x08, I(0x09, T0, T0, 0x9000));      /* lo: -0x7000 */
    put32(s + 0x0C, 0x03u << 26 | 0x40 >> 2);       /* jal 0x40 */
    put32(s + 0x20, 0x1C0);                          /* a pointer */
    {   /* relocations: offset, type | ofsbase << 8 | addrbase << 16 */
        static const uint32_t rel[5][2] = {{0x00, 5}, {0x04, 5}, {0x08, 6}, {0x0C, 4}, {0x20, 2}};
        for (int i = 0; i < 5; i++) { put32(elf + 0x340 + 8 * i, rel[i][0]); put32(elf + 0x344 + 8 * i, rel[i][1]); }
    }
    /* module info at 0x80: attr, version, name, gp, ent_top/end, stub_top/end (unrelocated values) */
    put16(s + mi, 0x0200); put16(s + mi + 2, 0x0101); memcpy(s + mi + 4, "TestModule", 10);
    put32(s + mi + 32, 0x8000); put32(s + mi + 36, 0xC0); put32(s + mi + 40, 0xD0);
    put32(s + mi + 44, 0xD0); put32(s + mi + 48, 0xE4);
    /* export at 0xC0: name 0, version, attr, len 4, 1 var, 0 funcs, table 0x100 */
    put16(s + 0xC0 + 6, 0x8000); s[0xC0 + 8] = 4; s[0xC0 + 9] = 1; put32(s + 0xC0 + 12, 0x100);
    put32(s + 0x100, 0xD632ACDBu); put32(s + 0x104, 0x40);
    /* import at 0xD0: name ptr 0x120, len 5, 2 funcs, nids 0x130, stubs 0x140 */
    put32(s + 0xD0, 0x120); s[0xD0 + 8] = 5; put16(s + 0xD0 + 10, 2); put32(s + 0xD0 + 12, 0x130); put32(s + 0xD0 + 16, 0x140);
    memcpy(s + 0x120, "sceTest", 8);
    put32(s + 0x130, 0x11111111u); put32(s + 0x134, 0x22222222u);

    memset(c, 0, sizeof *c);
    c->page[(base & 0x1FFFFFFFu) >> 16] = ram;
    c->page[((base & 0x1FFFFFFFu) >> 16) + 1] = ram + 0x10000;
    CHECK(prx_load(c, elf, sizeof elf, base, &m, err, sizeof err));
    if (c->stop) return;
    CHECK_STR(m.name, "TestModule");
    CHECK(m.relocs == 5 && m.gp == base + 0x8000 && m.module_start == base + 0x40);
    CHECK(m.end == base + 0x240);
    /* base + (0 << 16) - 0x7000 = 0x087FD000: hi 0x0880, lo 0xD000 */
    CHECK(alg_rd32(c, base) == I(0x0F, 0, T0, 0x0880) && alg_rd32(c, base + 4) == I(0x0F, 0, T1, 0x0880));
    CHECK(alg_rd32(c, base + 8) == I(0x09, T0, T0, 0xD000));
    CHECK(alg_rd32(c, base + 0x0C) == (0x03u << 26 | ((base + 0x40) >> 2 & 0x03FFFFFFu)));
    CHECK(alg_rd32(c, base + 0x20) == base + 0x1C0);
    CHECK(m.nimports == 2 && m.nlibs == 1);
    CHECK_STR(m.imports[1].lib, "sceTest");
    CHECK(m.imports[1].nid == 0x22222222u && m.imports[1].stub == base + 0x148);
    CHECK(alg_rd32(c, base + 0x148) == 0x03E00008u && alg_rd32(c, base + 0x14C) == ((PRX_SYSCALL_BASE + 1) << 6 | 0x0C));
    CHECK(alg_rd32(c, base + 0x200) == 0);   /* bss is zero */
    /* a relocation naming a segment that doesn't exist */
    put32(elf + 0x344, 6 | 5 << 8);
    CHECK(!prx_load(c, elf, sizeof elf, base, &m, err, sizeof err) && strstr(err, "segment"));
}

/* ---- VFPU (encodings from public VFPU documentation; register numbers: matrix << 2 | column,
   bit 5 = transposed (a row) for quads, row << 5 for singles) ---- */
#define VQ 0x8080u   /* quad size bits */
#define LVQ(vt, rs, off) (0x36u << 26 | (uint32_t)(rs) << 21 | ((uint32_t)(vt) & 31) << 16 | ((uint32_t)(off) & 0xFFFC) | ((uint32_t)(vt) >> 5 & 1))
#define SVQ(vt, rs, off) (0x3Eu << 26 | (uint32_t)(rs) << 21 | ((uint32_t)(vt) & 31) << 16 | ((uint32_t)(off) & 0xFFFC) | ((uint32_t)(vt) >> 5 & 1))
#define MTV(rt, vd) (0x48E00000u | (uint32_t)(rt) << 16 | (uint32_t)(vd))
#define MFV(rt, vs) (0x48600000u | (uint32_t)(rt) << 16 | (uint32_t)(vs))
#define VOP(op, vd, vs, vt, size) ((uint32_t)(op) | (uint32_t)(vt) << 16 | (uint32_t)(vs) << 8 | (uint32_t)(vd) | (size))
#define DATA_AT 32   /* data words start at CODE + 128 (16-byte aligned) */
#define F1 0x3F800000u
#define F2 0x40000000u
#define F3 0x40400000u
#define F4 0x40800000u

static float vf(int i) { return cpu.v[i]; }
static uint32_t word_at(uint32_t off) { return alg_rd32(&cpu, CODE + off); }

static void vrun(const uint32_t *prog, size_t n, const uint32_t *data, size_t nd)
{
    uint32_t all[64] = {0};
    memcpy(all, prog, n * 4);
    memcpy(all + DATA_AT, data, nd * 4);
    run(all, DATA_AT + nd);
}
#define VRUN(data, ...) do { const uint32_t prog_[] = {__VA_ARGS__}; vrun(prog_, sizeof prog_ / 4, data, sizeof data / 4); } while (0)

static void test_vfpu(void)
{
    static const uint32_t d1[] = {F1, F2, F3, F4, F4, F3, F2, F1};
    static const uint32_t d2[] = {F1, F2, F3, F4};
    static const uint32_t d3[] = {F1, 0x3F000000u, 0, 0x3E800000u};   /* 1, 0.5, 0, 0.25 */
    /* lv.q, vadd.q, sv.q; mfv of one lane */
    VRUN(d1, I(0x0F, 0, A0, 0x0880), LVQ(0, A0, 128), LVQ(1, A0, 144),
         VOP(0x60000000u, 2, 0, 1, VQ),                     /* vadd.q C020, C000, C010 */
         SVQ(2, A0, 192), MFV(T0, 2 | 2 << 5), BRK);       /* sv.q C020; mfv t0, S022 */
    CHECK(cpu.stop == ALG_STOP_BREAK);
    CHECK(word_at(192) == 0x40A00000u && word_at(204) == 0x40A00000u);   /* 5.0 in every lane */
    CHECK(cpu.r[T0] == 0x40A00000u);
    /* vscl.q takes a single as its scale (S701 = matrix 7, column 0, row 1) */
    VRUN(d2, I(0x0F, 0, A0, 0x0880), LVQ(0, A0, 128), I(0x0F, 0, T0, 0x4000), MTV(T0, 7 << 2 | 1 << 5),
         VOP(0x65000000u, 0, 0, 7 << 2 | 1 << 5, VQ), BRK);   /* vscl.q C000, C000, S701 */
    CHECK(vf(0) == 2.0f && vf(1) == 4.0f && vf(2) == 6.0f && vf(3) == 8.0f);
    /* vmmul.q reads its first matrix transposed: M200 = transpose(M000) x identity */
    VRUN(d2, I(0x0F, 0, A0, 0x0880),
         VOP(0xF3860000u, 0, 0, 0, VQ), LVQ(0, A0, 128),    /* vmzero.q M000; column 0 = 1 2 3 4 */
         VOP(0xF3830000u, 4, 0, 0, VQ),                     /* vmidt.q M100 */
         VOP(0xF0000000u, 8, 0, 4, VQ),                     /* vmmul.q M200, M000, M100 */
         SVQ(8 | 0x20, A0, 192), BRK);                      /* sv.q R200: row 0 of M200 */
    CHECK(word_at(192) == F1 && word_at(196) == F2 && word_at(200) == F3 && word_at(204) == F4);   /* row 0 = column 0 of M000 */
    CHECK(vf(32) == 1.0f && vf(33) == 0.0f && vf(34) == 0.0f && vf(35) == 0.0f);                   /* column 0 = row 0 of M000 */
    /* a source prefix (vpfxs w z y x) on vmov.q reverses the lanes, then resets */
    VRUN(d2, I(0x0F, 0, A0, 0x0880), LVQ(0, A0, 128),
         0xDC000000u | 3 | 2 << 2 | 1 << 4,                 /* vpfxs [w, z, y, x] */
         VOP(0xD0000000u, 1, 0, 0, VQ),                     /* vmov.q C010, C000 */
         VOP(0xD0000000u, 2, 0, 0, VQ), BRK);               /* vmov.q C020, C000: no prefix now */
    CHECK(vf(4) == 4.0f && vf(5) == 3.0f && vf(6) == 2.0f && vf(7) == 1.0f);
    CHECK(vf(8) == 1.0f && vf(11) == 4.0f);
    /* vfim (half float), viim (integer) */
    VRUN(d2, 0xDF800000u | 0 << 16 | 0x3E00u, 0xDF000000u | (1u << 5) << 16 | 0xFFFDu, BRK);
    CHECK(vf(0) == 1.5f && vf(1) == -3.0f);
    /* the game's colour packing (+012FC0): vscl by 255, vf2iz 23, vi2uc: bytes 255 127 0 63 */
    VRUN(d3, I(0x0F, 0, A0, 0x0880), LVQ(0, A0, 128), I(0x0F, 0, T0, 0x437F), MTV(T0, 7 << 2),
         VOP(0x65000000u, 0, 0, 7 << 2, VQ),                /* vscl.q C000, C000, S700 */
         VOP(0xD2200000u | 23u << 16, 0, 0, 0, VQ),         /* vf2iz.q C000, C000, 23 */
         VOP(0xD03C0000u, 4, 0, 0, VQ), MFV(T0, 4), BRK);   /* vi2uc.q S010, C000 */
    CHECK(cpu.r[T0] == 0x3F007FFFu);
    /* vcmp.s EQ then bvt 0: taken, its delay slot runs */
    VRUN(d2, VOP(0x6C000001u, 0, 0, 0, 0), 0x49010002u, I(0x09, ZERO, T0, 1), I(0x09, ZERO, T1, 1), BRK);
    CHECK(cpu.r[T0] == 1 && cpu.r[T1] == 0 && (cpu.vctl[3] & 0x31) == 0x31);
    /* vrot: the cosine's lane is imm bits 0-1, the sine's bits 2-3, bit 4 negates the sine (the game's
       pairs, imm 4 with 17, make a rotation's two columns this way) */
    VRUN(d3, I(0x0F, 0, A0, 0x0880), LVQ(0, A0, 128),
         VOP(0xF3A00000u, 1, 2 << 5, 4, VQ),                /* vrot.q C010, S002 (angle 0), [c, s, 0, 0] */
         VOP(0xF3A00000u, 2, 0, 17, VQ), BRK);              /* vrot.q C020, S000 (angle 1), [-s, c, 0, 0] */
    CHECK(vf(4) == 1.0f && vf(5) == 0.0f && vf(6) == 0.0f && vf(7) == 0.0f);
    CHECK(vf(8) == -1.0f && fabsf(vf(9)) < 1e-6f && vf(10) == 0.0f && vf(11) == 0.0f);
}

int main(void)
{
    test_alu();
    test_allegrex();
    test_muldiv();
    test_branches();
    test_memory();
    test_fpu();
    test_stops();
    test_disasm();
    test_prx();
    test_vfpu();
    TEST_DONE();
}
