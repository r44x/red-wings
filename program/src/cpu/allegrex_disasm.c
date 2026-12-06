/* Allegrex disassembler for stop reports and the trace: same opcode map as allegrex.c. */
#include "cpu/allegrex.h"

#include <stdio.h>

const char *const alg_reg_names[32] = {
    "zero", "at", "v0", "v1", "a0", "a1", "a2", "a3", "t0", "t1", "t2", "t3", "t4", "t5", "t6", "t7",
    "s0", "s1", "s2", "s3", "s4", "s5", "s6", "s7", "t8", "t9", "k0", "k1", "gp", "sp", "fp", "ra"};

#define RS alg_reg_names[(inst >> 21) & 31]
#define RT alg_reg_names[(inst >> 16) & 31]
#define RD alg_reg_names[(inst >> 11) & 31]
#define SA ((inst >> 6) & 31)
#define FUNCT (inst & 63)
#define SIMM ((int)(int16_t)(inst & 0xFFFF))
#define UIMM (inst & 0xFFFFu)
#define BTARGET (pc + 4 + ((uint32_t)SIMM << 2))
#define FT ((inst >> 16) & 31)
#define FS ((inst >> 11) & 31)
#define FD ((inst >> 6) & 31)

void alg_disasm(uint32_t inst, uint32_t pc, char *o, size_t n)
{
    static const char *const alu3[64] = {
        [0x20] = "add", [0x21] = "addu", [0x22] = "sub", [0x23] = "subu", [0x24] = "and", [0x25] = "or",
        [0x26] = "xor", [0x27] = "nor", [0x2A] = "slt", [0x2B] = "sltu", [0x2C] = "max", [0x2D] = "min",
        [0x0A] = "movz", [0x0B] = "movn"};
    static const char *const hilo2[64] = {
        [0x18] = "mult", [0x19] = "multu", [0x1A] = "div", [0x1B] = "divu", [0x1C] = "madd",
        [0x1D] = "maddu", [0x2E] = "msub", [0x2F] = "msubu"};
    static const char *const trap[64] = {
        [0x30] = "tge", [0x31] = "tgeu", [0x32] = "tlt", [0x33] = "tltu", [0x34] = "teq", [0x36] = "tne"};
    static const char *const imm[64] = {
        [0x08] = "addi", [0x09] = "addiu", [0x0A] = "slti", [0x0B] = "sltiu"};
    static const char *const immu[64] = {[0x0C] = "andi", [0x0D] = "ori", [0x0E] = "xori"};
    static const char *const mem[64] = {
        [0x20] = "lb", [0x21] = "lh", [0x22] = "lwl", [0x23] = "lw", [0x24] = "lbu", [0x25] = "lhu",
        [0x26] = "lwr", [0x28] = "sb", [0x29] = "sh", [0x2A] = "swl", [0x2B] = "sw", [0x2E] = "swr",
        [0x30] = "ll", [0x38] = "sc"};
    static const char *const br2[64] = {
        [0x04] = "beq", [0x05] = "bne", [0x14] = "beql", [0x15] = "bnel"};
    static const char *const br1[64] = {
        [0x06] = "blez", [0x07] = "bgtz", [0x16] = "blezl", [0x17] = "bgtzl"};
    static const char *const regimm[32] = {
        [0x00] = "bltz", [0x01] = "bgez", [0x02] = "bltzl", [0x03] = "bgezl",
        [0x10] = "bltzal", [0x11] = "bgezal", [0x12] = "bltzall", [0x13] = "bgezall"};
    static const char *const fpu3[64] = {[0] = "add.s", [1] = "sub.s", [2] = "mul.s", [3] = "div.s"};
    static const char *const fpu2[64] = {
        [4] = "sqrt.s", [5] = "abs.s", [6] = "mov.s", [7] = "neg.s", [0x0C] = "round.w.s",
        [0x0D] = "trunc.w.s", [0x0E] = "ceil.w.s", [0x0F] = "floor.w.s", [0x24] = "cvt.w.s"};
    static const char *const fcond[16] = {"f", "un", "eq", "ueq", "olt", "ult", "ole", "ule",
                                          "sf", "ngle", "seq", "ngl", "lt", "nge", "le", "ngt"};
    uint32_t op = inst >> 26;

    if (inst == 0) { snprintf(o, n, "nop"); return; }
    switch (op) {
    case 0x00:
        switch (FUNCT) {
        case 0x00: snprintf(o, n, "sll %s, %s, %u", RD, RT, SA); return;
        case 0x02: snprintf(o, n, "%s %s, %s, %u", (inst >> 21) & 1 ? "rotr" : "srl", RD, RT, SA); return;
        case 0x03: snprintf(o, n, "sra %s, %s, %u", RD, RT, SA); return;
        case 0x04: snprintf(o, n, "sllv %s, %s, %s", RD, RT, RS); return;
        case 0x06: snprintf(o, n, "%s %s, %s, %s", SA & 1 ? "rotrv" : "srlv", RD, RT, RS); return;
        case 0x07: snprintf(o, n, "srav %s, %s, %s", RD, RT, RS); return;
        case 0x08: snprintf(o, n, "jr %s", RS); return;
        case 0x09: snprintf(o, n, "jalr %s, %s", RD, RS); return;
        case 0x0C: snprintf(o, n, "syscall 0x%X", (inst >> 6) & 0xFFFFF); return;
        case 0x0D: snprintf(o, n, "break 0x%X", (inst >> 6) & 0xFFFFF); return;
        case 0x0F: snprintf(o, n, "sync"); return;
        case 0x10: snprintf(o, n, "mfhi %s", RD); return;
        case 0x11: snprintf(o, n, "mthi %s", RS); return;
        case 0x12: snprintf(o, n, "mflo %s", RD); return;
        case 0x13: snprintf(o, n, "mtlo %s", RS); return;
        case 0x16: snprintf(o, n, "clz %s, %s", RD, RS); return;
        case 0x17: snprintf(o, n, "clo %s, %s", RD, RS); return;
        default: break;
        }
        if (alu3[FUNCT]) { snprintf(o, n, "%s %s, %s, %s", alu3[FUNCT], RD, RS, RT); return; }
        if (hilo2[FUNCT]) { snprintf(o, n, "%s %s, %s", hilo2[FUNCT], RS, RT); return; }
        if (trap[FUNCT]) { snprintf(o, n, "%s %s, %s", trap[FUNCT], RS, RT); return; }
        break;
    case 0x01:
        if (regimm[(inst >> 16) & 31]) { snprintf(o, n, "%s %s, 0x%08X", regimm[(inst >> 16) & 31], RS, BTARGET); return; }
        break;
    case 0x02: snprintf(o, n, "j 0x%08X", ((pc + 4) & 0xF0000000u) | (inst & 0x03FFFFFFu) << 2); return;
    case 0x03: snprintf(o, n, "jal 0x%08X", ((pc + 4) & 0xF0000000u) | (inst & 0x03FFFFFFu) << 2); return;
    case 0x0F: snprintf(o, n, "lui %s, 0x%04X", RT, UIMM); return;
    case 0x11: {
        uint32_t fmt = (inst >> 21) & 31;
        if (fmt == 0) { snprintf(o, n, "mfc1 %s, f%u", RT, FS); return; }
        if (fmt == 2) { snprintf(o, n, "cfc1 %s, fcr%u", RT, FS); return; }
        if (fmt == 4) { snprintf(o, n, "mtc1 %s, f%u", RT, FS); return; }
        if (fmt == 6) { snprintf(o, n, "ctc1 %s, fcr%u", RT, FS); return; }
        if (fmt == 8 && FT < 4) {
            static const char *const bc[4] = {"bc1f", "bc1t", "bc1fl", "bc1tl"};
            snprintf(o, n, "%s 0x%08X", bc[FT], BTARGET);
            return;
        }
        if (fmt == 0x10) {
            if (fpu3[FUNCT]) { snprintf(o, n, "%s f%u, f%u, f%u", fpu3[FUNCT], FD, FS, FT); return; }
            if (fpu2[FUNCT]) { snprintf(o, n, "%s f%u, f%u", fpu2[FUNCT], FD, FS); return; }
            if (FUNCT >= 0x30) { snprintf(o, n, "c.%s.s f%u, f%u", fcond[FUNCT & 15], FS, FT); return; }
        }
        if (fmt == 0x14 && FUNCT == 0x20) { snprintf(o, n, "cvt.s.w f%u, f%u", FD, FS); return; }
        break;
    }
    case 0x1C:
        if (FUNCT == 0x24) { snprintf(o, n, "mfic %s", RT); return; }
        if (FUNCT == 0x26) { snprintf(o, n, "mtic %s", RT); return; }
        break;
    case 0x1F: {
        uint32_t rd = (inst >> 11) & 31;
        if (FUNCT == 0x00) { snprintf(o, n, "ext %s, %s, %u, %u", RT, RS, SA, rd + 1); return; }
        if (FUNCT == 0x04) { snprintf(o, n, "ins %s, %s, %u, %u", RT, RS, SA, rd - SA + 1); return; }
        if (FUNCT == 0x20) {
            const char *m = SA == 2 ? "wsbh" : SA == 3 ? "wsbw" : SA == 0x10 ? "seb" : SA == 0x14 ? "bitrev"
                          : SA == 0x18 ? "seh" : NULL;
            if (m) { snprintf(o, n, "%s %s, %s", m, RD, RT); return; }
        }
        break;
    }
    case 0x2F: snprintf(o, n, "cache 0x%X, %d(%s)", (inst >> 16) & 31, SIMM, RS); return;
    case 0x31: snprintf(o, n, "lwc1 f%u, %d(%s)", FT, SIMM, RS); return;
    case 0x39: snprintf(o, n, "swc1 f%u, %d(%s)", FT, SIMM, RS); return;
    case 0x12: case 0x18: case 0x19: case 0x1B: case 0x32: case 0x34: case 0x35: case 0x36:
    case 0x37: case 0x3A: case 0x3C: case 0x3D: case 0x3E: case 0x3F:
        snprintf(o, n, "vfpu.%02X 0x%08X", op, inst);
        return;
    default: break;
    }
    if (br2[op]) { snprintf(o, n, "%s %s, %s, 0x%08X", br2[op], RS, RT, BTARGET); return; }
    if (br1[op]) { snprintf(o, n, "%s %s, 0x%08X", br1[op], RS, BTARGET); return; }
    if (imm[op]) { snprintf(o, n, "%s %s, %s, %d", imm[op], RT, RS, SIMM); return; }
    if (immu[op]) { snprintf(o, n, "%s %s, %s, 0x%X", immu[op], RT, RS, UIMM); return; }
    if (mem[op]) { snprintf(o, n, "%s %s, %d(%s)", mem[op], RT, SIMM, RS); return; }
    snprintf(o, n, ".word 0x%08X", inst);
}
