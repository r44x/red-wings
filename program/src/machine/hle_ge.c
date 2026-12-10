/* sceGe_user and the GE's display-list processor. Command numbers from the public SDK
   (pspsdk gu/guInternal.h, "GECommand"); list states and callbacks from pspge.h. A list runs at
   once when it is queued, up to its stall address; drawing commands go to the rasterizer
   (gpu/raster.c). */
#include "machine/hle.h"

#include "gpu/raster.h"
#include "core/thread.h"

#include <stdlib.h>

#define GE_LISTS 64
#define GE_CBS 16

enum {
    CMD_NOP = 0x00, CMD_VADDR = 0x01, CMD_IADDR = 0x02, CMD_PRIM = 0x04, CMD_BEZIER = 0x05, CMD_SPLINE = 0x06,
    CMD_BBOX = 0x07, CMD_JUMP = 0x08, CMD_BJUMP = 0x09, CMD_CALL = 0x0A, CMD_RET = 0x0B, CMD_END = 0x0C,
    CMD_SIGNAL = 0x0E, CMD_FINISH = 0x0F, CMD_BASE = 0x10, CMD_OFFSET = 0x13, CMD_ORIGIN = 0x14,
    CMD_BONE_NUM = 0x2A, CMD_BONE_DATA = 0x2B, CMD_WORLD_NUM = 0x3A, CMD_WORLD_DATA = 0x3B,
    CMD_VIEW_NUM = 0x3C, CMD_VIEW_DATA = 0x3D, CMD_PROJ_NUM = 0x3E, CMD_PROJ_DATA = 0x3F,
    CMD_TGEN_NUM = 0x40, CMD_TGEN_DATA = 0x41, CMD_CLUT_LOAD = 0xC4, CMD_TRANSFER_START = 0xEA,
};

typedef enum { GL_FREE = -1, GL_DONE = 0, GL_QUEUED = 1, GL_DRAWING = 2, GL_STALLED = 3 } gl_state;

typedef struct {
    gl_state state;
    uint32_t start, pc, stall;
    int cbid;
    uint32_t stack[32];
    int sp;
    bool finished;      /* a FINISH was seen: the next END completes the list */
    uint32_t finish_arg;
} ge_list;

struct gpu {
    raster r;            /* the drawing state (registers, matrices) */
    ge_list list[GE_LISTS];
    struct { bool used; uint32_t signal_func, signal_arg, finish_func, finish_arg; } cb[GE_CBS];
    uint64_t commands;
};

void ge_create(psp *p)
{
    p->ge = calloc(1, sizeof *p->ge);
    if (!p->ge) return;
    for (int i = 0; i < GE_LISTS; i++) p->ge->list[i].state = GL_FREE;
    raster_init(&p->ge->r, p);
}

void ge_destroy(psp *p)
{
    if (p->ge) raster_free(&p->ge->r);
    free(p->ge);
    p->ge = NULL;
}

static uint32_t ge_addr(const gpu *g, uint32_t arg)
{
    return ((((g->r.reg[CMD_BASE] & 0x0F0000u) << 8) | (arg & 0xFFFFFFu)) + g->r.offset) & 0x0FFFFFFFu;
}

static void ge_callback(psp *p, gpu *g, int cbid, bool finish, uint32_t arg)
{
    if (cbid < 0 || cbid >= GE_CBS || !g->cb[cbid].used) return;
    raster_flush(&g->r);   /* the callback is guest code: it may read what the list drew */
    uint32_t fn = finish ? g->cb[cbid].finish_func : g->cb[cbid].signal_func;
    if (fn) k_call_guest(p, fn, arg & 0xFFFFu, finish ? g->cb[cbid].finish_arg : g->cb[cbid].signal_arg, 0, PSP_INTR_STACK_TOP);
}

void psp_set_render_scale(psp *p, int scale) { if (p->ge) raster_set_scale(&p->ge->r, scale); }
int psp_render_scale(const psp *p) { return p->ge ? p->ge->r.scale : 1; }
void psp_set_game_font(psp *p, const raster_font *font) { if (p->ge) p->ge->r.font = font; }
const uint8_t *ge_hd_frame(psp *p, uint32_t addr, int w, int bpp) { return p->ge ? raster_hd_frame(&p->ge->r, addr, w, bpp) : NULL; }

static void ge_run_list(psp *p, int id);

/* Runs a list until it ends or reaches its stall address. */
static void ge_run(psp *p, int id)
{
    uint64_t t0 = p->slow_ns ? rw_now_ns() : 0;
    ge_run_list(p, id);
    raster_lists_done(&p->ge->r);
    if (t0) p->prof_ge_ns += rw_now_ns() - t0;
}

static void ge_run_list(psp *p, int id)
{
    gpu *g = p->ge;
    ge_list *l = &g->list[id];
    l->state = GL_DRAWING;
    for (uint32_t guard = 0; guard < 50000000u; guard++) {
        uint32_t w, cmd, arg;
        if (l->stall && l->pc == l->stall) { l->state = GL_STALLED; return; }
        w = psp_r32(p, l->pc);
        if (!psp_ptr(p, l->pc, 4)) { psp_stop(p, "GE list %d runs outside memory at 0x%08X", id, l->pc); l->state = GL_DONE; return; }
        cmd = w >> 24;
        arg = w & 0xFFFFFFu;
        l->pc += 4;
        g->commands++;
        switch (cmd) {
        case CMD_JUMP: l->pc = ge_addr(g, arg) & ~3u; continue;
        case CMD_BJUMP: if (g->r.bbox_out) l->pc = ge_addr(g, arg) & ~3u; continue;
        case CMD_CALL:
            if (l->sp >= 30) { psp_stop(p, "GE list %d: calls nested too deep", id); return; }
            l->stack[l->sp++] = l->pc;
            l->stack[l->sp++] = g->r.offset;
            l->pc = ge_addr(g, arg) & ~3u;
            continue;
        case CMD_RET:
            if (l->sp < 2) { psp_stop(p, "GE list %d: RET without CALL at 0x%08X", id, l->pc - 4); return; }
            g->r.offset = l->stack[--l->sp];
            l->pc = l->stack[--l->sp];
            continue;
        case CMD_FINISH:
            l->finished = true;
            l->finish_arg = arg;
            continue;
        case CMD_SIGNAL: {
            uint32_t behaviour = arg >> 16 & 0xFF;
            uint32_t next = psp_r32(p, l->pc);   /* the END that follows */
            if (behaviour >= 0x10) {
                psp_stop(p, "GE SIGNAL behaviour 0x%02X (arg 0x%06X) isn't written yet", behaviour, arg);
                return;
            }
            l->pc += (next >> 24) == CMD_END ? 4 : 0;
            ge_callback(p, g, l->cbid, false, arg);
            continue;
        }
        case CMD_END:
            if (l->finished) {
                l->state = GL_DONE;
                ge_callback(p, g, l->cbid, true, l->finish_arg);
                return;
            }
            l->state = GL_DONE;
            return;
        case CMD_BASE: g->r.reg[CMD_BASE] = arg; continue;
        case CMD_OFFSET: g->r.offset = arg << 8; continue;
        case CMD_ORIGIN: g->r.offset = l->pc - 4; continue;
        case CMD_VADDR: g->r.vaddr = ge_addr(g, arg); continue;
        case CMD_IADDR: g->r.iaddr = ge_addr(g, arg); continue;
        default:
            raster_command(&g->r, cmd, arg);
            if (p->stop_msg[0]) return;
            continue;
        }
    }
    psp_stop(p, "GE list %d doesn't end (50 million commands)", id);
}

/* ---- sceGe_user ---- */

static void ge_edram_get_addr(psp *p) { hle_ret(p, PSP_VRAM_BASE); }

static void ge_enqueue(psp *p)
{
    gpu *g = p->ge;
    int id = -1;
    for (int i = 0; i < GE_LISTS; i++) if (g->list[i].state == GL_FREE || g->list[i].state == GL_DONE) { id = i; break; }
    if (id < 0) { psp_stop(p, "more than %d GE lists queued", GE_LISTS); return; }
    memset(&g->list[id], 0, sizeof g->list[id]);
    g->list[id].start = g->list[id].pc = ARG(0) & 0x0FFFFFFFu;
    g->list[id].stall = ARG(1) & 0x0FFFFFFFu;
    g->list[id].cbid = (int)ARG(2);
    g->list[id].state = GL_QUEUED;
    hle_ret(p, (uint32_t)id);
    ge_run(p, id);
}

static void ge_update_stall_addr(psp *p)
{
    gpu *g = p->ge;
    uint32_t id = ARG(0);
    if (id >= GE_LISTS || g->list[id].state == GL_FREE) { hle_ret(p, 0x80000100u); return; }
    g->list[id].stall = ARG(1) & 0x0FFFFFFFu;
    hle_ret(p, 0);
    if (g->list[id].state == GL_STALLED || g->list[id].state == GL_QUEUED) ge_run(p, (int)id);
}

static void ge_list_sync(psp *p)
{
    gpu *g = p->ge;
    uint32_t id = ARG(0);
    if (id >= GE_LISTS || g->list[id].state == GL_FREE) { hle_ret(p, 0x80000100u); return; }
    if (ARG(1) == 1) {   /* peek */
        static const uint32_t states[] = {0, 1, 2, 3};
        hle_ret(p, states[g->list[id].state]);
        return;
    }
    if (g->list[id].state == GL_STALLED) { psp_stop(p, "sceGeListSync waits on GE list %u, stalled at 0x%08X", id, g->list[id].pc); return; }
    hle_ret(p, 0);
}

static void ge_draw_sync(psp *p)
{
    gpu *g = p->ge;
    if (ARG(0) == 1) {
        for (int i = 0; i < GE_LISTS; i++) if (g->list[i].state == GL_STALLED) { hle_ret(p, 3); return; }
        hle_ret(p, 0);
        return;
    }
    for (int i = 0; i < GE_LISTS; i++)
        if (g->list[i].state == GL_STALLED) { psp_stop(p, "sceGeDrawSync waits on GE list %d, stalled at 0x%08X", i, g->list[i].pc); return; }
    hle_ret(p, 0);
}

static void ge_set_callback(psp *p)
{
    gpu *g = p->ge;
    uint32_t a = ARG(0);
    for (int i = 0; i < GE_CBS; i++) {
        if (g->cb[i].used) continue;
        g->cb[i].used = true;
        g->cb[i].signal_func = psp_r32(p, a);
        g->cb[i].signal_arg = psp_r32(p, a + 4);
        g->cb[i].finish_func = psp_r32(p, a + 8);
        g->cb[i].finish_arg = psp_r32(p, a + 12);
        hle_ret(p, (uint32_t)i);
        return;
    }
    hle_ret(p, KE_NO_MEMORY);
}

static void ge_unset_callback(psp *p)
{
    if (ARG(0) < GE_CBS) p->ge->cb[ARG(0)].used = false;
    hle_ret(p, 0);
}

static void ge_break(psp *p) { hle_ret(p, 0); }
static void ge_continue(psp *p) { hle_ret(p, 0); }

const hle_entry hle_ge_table[] = {
    {"sceGeEdramGetAddr", ge_edram_get_addr},
    {"sceGeListEnQueue", ge_enqueue},
    {"sceGeListEnQueueHead", ge_enqueue},
    {"sceGeListUpdateStallAddr", ge_update_stall_addr},
    {"sceGeListSync", ge_list_sync},
    {"sceGeDrawSync", ge_draw_sync},
    {"sceGeSetCallback", ge_set_callback},
    {"sceGeUnsetCallback", ge_unset_callback},
    {"sceGeBreak", ge_break},
    {"sceGeContinue", ge_continue},
    {NULL, NULL},
};
