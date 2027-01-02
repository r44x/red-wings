/* Memory map from public PSP documentation (main memory 0x08000000, user partition 0x08800000,
   VRAM 0x04000000, scratchpad 0x00010000); see PCUP/knowledge/psp.md. The run loop: the current
   thread runs until a system call or the next timed event (vblank, a delay's end); time advances
   with the instructions executed, so a run is the same every time. */
#include "machine/psp.h"

#include "core/log.h"
#include "core/thread.h"
#include "cpu/allegrex_ops.h"
#include "games/fixes.h"
#include "machine/hle.h"

#include <stdlib.h>
#include <string.h>

typedef struct { const char *lib; uint32_t nid; const char *name; } nid_name;
static const nid_name nid_names[] = {
#include "machine/psp_nids.inc"
};

static void map(alg_cpu *c, uint32_t addr, uint8_t *host, uint32_t size)
{
    for (uint32_t o = 0; o < size; o += 0x10000u) c->page[((addr + o) & 0x1FFFFFFFu) >> ALG_PAGE_BITS] = host + o;
}

psp *psp_create(void)
{
    psp *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    p->cpu = &p->cpu_own;
    p->ram = calloc(1, PSP_RAM_SIZE);
    p->vram = calloc(1, PSP_VRAM_SIZE);
    p->scratch = calloc(1, 0x10000u);
    if (!p->ram || !p->vram || !p->scratch) { psp_destroy(p); return NULL; }
    map(p->cpu, PSP_RAM_BASE, p->ram, PSP_RAM_SIZE);
    map(p->cpu, PSP_VRAM_BASE, p->vram, PSP_VRAM_SIZE);
    /* VRAM is mirrored four times over 0x04000000-0x047FFFFF (swizzled views); same memory here */
    for (uint32_t m = 1; m < 4; m++) map(p->cpu, PSP_VRAM_BASE + m * PSP_VRAM_SIZE, p->vram, PSP_VRAM_SIZE);
    map(p->cpu, PSP_SCRATCH_BASE, p->scratch, 0x10000u);   /* 16 KiB used; the page is 64 KiB */
    p->stop_import = -1;
    p->cur = -1;
    p->cpu_mhz = PSP_CPU_MHZ_DEFAULT;
    p->language = 1;
    p->enter_button = 1;
    return p;
}

void psp_set_region(psp *p, const char *title_id)
{
    bool japan = title_id && strlen(title_id) > 2 && title_id[2] == 'J';
    p->language = japan ? 0 : 1;
    p->enter_button = japan ? 0 : 1;
}

void psp_destroy(psp *p)
{
    if (!p) return;
    io_close_all(p);
    ge_destroy(p);
    sas_destroy(p);
    atrac_destroy(p);
    psmf_destroy(p);
    free(p->mix);
    if (p->have_disc) psp_disc_close(&p->disc);
    free(p->ram);
    free(p->vram);
    free(p->scratch);
    free(p->cpu->native);   /* the recompiled code's table (recomp/recomp.c); a module's CPU is free again */
    p->cpu->native = NULL;
    free(p);
}

static const char *import_name(const prx_import *im)
{
    for (size_t i = 0; i < sizeof nid_names / sizeof nid_names[0]; i++)
        if (nid_names[i].nid == im->nid && strcmp(nid_names[i].lib, im->lib) == 0) return nid_names[i].name;
    return NULL;
}

static void bind_hle(psp *p)
{
    const hle_entry *tables[] = {hle_kernel_table, hle_io_table, hle_misc_table, hle_ge_table, hle_sas_table, hle_atrac_table,
                                  hle_psmf_table};
    int bound = 0;
    for (int i = 0; i < p->mod.nimports; i++) {
        const char *name = import_name(&p->mod.imports[i]);
        p->hle_name[i] = name;
        p->hle[i] = NULL;
        if (!name) continue;
        for (size_t t = 0; t < sizeof tables / sizeof tables[0] && !p->hle[i]; t++)
            for (const hle_entry *e = tables[t]; e->name; e++)
                if (strcmp(e->name, name) == 0) { p->hle[i] = e->fn; bound++; break; }
    }
    LOGI(SUB_MACHINE, "%d of %d imported functions have a host version", bound, p->mod.nimports);
}

bool psp_load(psp *p, const uint8_t *elf, size_t n, const char *dump, const char *ms_root, char *err, size_t cap)
{
    static const char boot_path[] = "disc0:/PSP_GAME/SYSDIR/EBOOT.BIN";
    alg_cpu *c = p->cpu;
    uint32_t path_addr = PSP_RAM_BASE + 0x200u, prio = 0x20, stack = 0x40000, attr = 0x80000000u;
    uint32_t uid;
    if (!prx_load(c, elf, n, PSP_LOAD_BASE, &p->mod, err, cap)) return false;
    fixes_apply(c, p->mod.seg_addr[0], p->mod.end);   /* before anything reads or recompiles the code */
    if (dump && dump[0]) {
        if (!psp_disc_open(&p->disc, dump, err, cap)) return false;
        psp_disc_read_ahead(&p->disc);
        p->have_disc = true;
    }
    snprintf(p->ms_root, sizeof p->ms_root, "%s", ms_root ? ms_root : "");
    alg_reset(c, 0);

    /* trampolines the machine catches */
    alg_wr32(c, PSP_THREAD_RETURN_ADDR, PSP_SC_THREAD_RETURN << 6 | 0x0Cu);
    alg_wr32(c, PSP_CALL_RETURN_ADDR, PSP_SC_CALL_RETURN << 6 | 0x0Cu);
    memcpy(p->ram + (path_addr - PSP_RAM_BASE), boot_path, sizeof boot_path);

    /* user memory: the module sits at its bottom */
    p->heap_lo = PSP_USER_BASE;
    p->heap_hi = PSP_RAM_BASE + PSP_RAM_SIZE;
    uid = k_alloc(p, ((p->mod.end + 0xFFu) & ~0xFFu) - PSP_USER_BASE, 2, PSP_USER_BASE, "module");
    if (uid & 0x80000000u) { snprintf(err, cap, "the module doesn't fit in user memory"); return false; }

    bind_hle(p);
    ge_create(p);
    sas_create(p);
    atrac_create(p);

    /* the first thread runs module_start(args, argp); its priority, stack and attributes come
       from the module's exported start parameters when it has them */
    if (p->mod.start_param) {
        uint32_t cnt = psp_r32(p, p->mod.start_param);
        if (cnt >= 1 && psp_r32(p, p->mod.start_param + 4)) prio = psp_r32(p, p->mod.start_param + 4);
        if (cnt >= 2 && psp_r32(p, p->mod.start_param + 8)) stack = psp_r32(p, p->mod.start_param + 8);
        if (cnt >= 3) attr |= psp_r32(p, p->mod.start_param + 12);
        LOGI(SUB_MACHINE, "start parameters: priority 0x%X, stack 0x%X, attributes 0x%X", prio, stack, attr);
    }
    uid = k_create_thread(p, "module_start", p->mod.module_start, (int)prio, stack, attr);
    if (uid & 0x80000000u) { snprintf(err, cap, "can't create the first thread (0x%08X)", uid); return false; }
    k_start_thread(p, k_thread_index(p, uid), sizeof boot_path, path_addr);
    p->next_vblank_ns = PSP_VBLANK_NS;
    p->stop_import = -1;
    p->stop_msg[0] = 0;
    k_reschedule(p);
    return true;
}

/* ---- running ---- */

bool psp_dispatch(psp *p, uint32_t code)
{
    alg_cpu *c = p->cpu;
    uint32_t idx = code - PRX_SYSCALL_BASE;
    p->syscalls++;
    if (code == PSP_SC_THREAD_RETURN) {
        if (p->in_call || p->cur < 0) { psp_stop(p, "a thread returned inside an interrupt handler"); return false; }
        LOGD(SUB_MACHINE, "thread %s returned 0x%08X", p->th[p->cur].name, c->r[2]);
        k_exit_thread(p, p->cur, (int32_t)c->r[2]);
        c->stop = ALG_RUNNING;
        return true;
    }
    if (code < PRX_SYSCALL_BASE || idx >= (uint32_t)p->mod.nimports) {
        psp_stop(p, "syscall 0x%X is not an import", code);
        return false;
    }
    if (!p->hle[idx]) {
        p->stop_import = (int)idx;
        p->stop_ra = c->r[31];
        return false;
    }
    c->stop = ALG_RUNNING;
    if (p->trace_hle)
        LOGI(SUB_MACHINE, "%s(%08X, %08X, %08X, %08X) from %08X", p->hle_name[idx], c->r[4], c->r[5], c->r[6], c->r[7], c->r[31] - 8);
    p->hle[idx](p);
    if (p->trace_hle && p->cur >= 0) LOGI(SUB_MACHINE, "  -> %08X", c->r[2]);
    return c->stop == ALG_RUNNING;
}

/* Runs after every system call: one pass over the objects finds the threads with notified callbacks
   (usually none), rather than a pass per waiting thread (a quarter of the main thread's time). No pass
   at all until a callback is notified (k_notify_callback): the pass over 1,024 objects after each of
   the game's system calls was a tenth of the game thread. */
static void run_waiting_callbacks(psp *p)
{
    uint64_t pending = 0;
    bool any = false;
    if (!p->cb_notified) return;
    for (int i = 1; i < K_MAX_OBJS; i++)
        if (p->obj[i].type == KO_CALLBACK && p->obj[i].notify_count) {
            any = true;
            if (p->obj[i].cb_thread >= 0 && p->obj[i].cb_thread < K_MAX_THREADS) pending |= 1ull << p->obj[i].cb_thread;
        }
    if (!any) p->cb_notified = false;
    for (int t = 0; pending && t < K_MAX_THREADS; t++) {
        k_thread *th = &p->th[t];
        if (!(pending >> t & 1) || th->state != TS_WAITING || !th->wait_cb) continue;
        /* run them on that thread's stack, as the thread would while it waits */
        {
            int keep = p->cur;
            uint32_t keep_regs[32], keep_pc = p->cpu->pc, keep_npc = p->cpu->npc;
            memcpy(keep_regs, p->cpu->r, sizeof keep_regs);
            p->cur = t;
            p->cpu->r[29] = th->ctx.r[29];
            k_run_callbacks(p);
            memcpy(p->cpu->r, keep_regs, sizeof keep_regs);
            p->cpu->pc = keep_pc;
            p->cpu->npc = keep_npc;
            p->cur = keep;
        }
    }
}

/* A vblank whose work took the host longer than slow_ns (the game window: one vblank, so every frame
   that missed 60 fps): where the time went (the rest is the game's code). The window's wait for the
   next vblank is left out. */
static void slow_vblank(psp *p)
{
    uint64_t now = rw_now_ns(), dt = now - p->prof_t0;
    dt -= p->prof_wait_ns < dt ? p->prof_wait_ns : dt;
    if (p->prof_t0 && dt > p->slow_ns) {
        uint64_t known = p->prof_ge_ns + p->prof_io_ns + p->prof_sd_ns + p->prof_at3_ns + p->prof_mix_ns + p->prof_show_ns;
        uint64_t n = p->cpu->steps - p->prof_steps, nat = p->cpu->native_steps - p->prof_native;
        LOGI(SUB_MACHINE, "slow vblank %llu: %.1f ms (GE %.1f, disc %.1f for %llu KiB, save data %.1f, ATRAC %.1f, mixing %.1f, "
             "showing the frame %.1f, the rest %.1f; %.2fM instructions, %.0f%% recompiled; %llu frames shown)", (unsigned long long)p->vblanks, (double)dt / 1e6, (double)p->prof_ge_ns / 1e6,
             (double)p->prof_io_ns / 1e6, (unsigned long long)(p->prof_io_bytes >> 10), (double)p->prof_sd_ns / 1e6,
             (double)p->prof_at3_ns / 1e6, (double)p->prof_mix_ns / 1e6, (double)p->prof_show_ns / 1e6, (double)(dt > known ? dt - known : 0) / 1e6,
             (double)n / 1e6, n ? 100.0 * (double)nat / (double)n : 100.0, (unsigned long long)p->frames);
    }
    p->prof_t0 = now;
    p->prof_steps = p->cpu->steps;
    p->prof_native = p->cpu->native_steps;
    p->prof_ge_ns = p->prof_io_ns = p->prof_io_bytes = p->prof_sd_ns = p->prof_at3_ns = p->prof_mix_ns = 0;
    p->prof_show_ns = p->prof_wait_ns = 0;
}

static void vblank(psp *p)
{
    if (p->slow_ns) slow_vblank(p);
    p->vblanks++;
    for (int t = 0; t < K_MAX_THREADS; t++) {
        k_thread *th = &p->th[t];
        if (th->state == TS_WAITING && th->wait == W_VBLANK && (uint32_t)p->vblanks >= th->wait_a) k_wake(p, t, th->wait_b);
    }
    for (int i = 0; i < K_MAX_SUBINTR; i++) {
        if (p->vblank_intr[i].handler && p->vblank_intr[i].enabled)
            k_call_guest(p, p->vblank_intr[i].handler, (uint32_t)i, p->vblank_intr[i].arg, 0, PSP_INTR_STACK_TOP);
    }
    {
        uint64_t t0 = p->slow_ns ? rw_now_ns() : 0;
        audio_flush(p);
        if (t0) p->prof_mix_ns += rw_now_ns() - t0;
    }
    if (p->on_vblank) p->on_vblank(p, p->on_vblank_user);
}

static void events(psp *p)
{
    while (p->now_ns >= p->next_vblank_ns) {
        p->next_vblank_ns += PSP_VBLANK_NS;
        vblank(p);
    }
    for (int t = 0; t < K_MAX_THREADS; t++) {
        k_thread *th = &p->th[t];
        if (th->state != TS_WAITING || !th->wake_ns || th->wake_ns > p->now_ns) continue;
        if (th->wait == W_LWMUTEX) {
            int o = k_uid_index(p, (uint32_t)th->wait_uid, KO_LWMUTEX);
            if (o >= 0) psp_w32(p, p->obj[o].addr + 12, psp_r32(p, p->obj[o].addr + 12) - 1);
        }
        k_wake(p, t, th->wait == W_DELAY || th->wait == W_AUDIO || th->wait == W_SLEEP ? 0 : KE_WAIT_TIMEOUT);
    }
    run_waiting_callbacks(p);
}

static uint64_t next_event_ns(const psp *p)
{
    uint64_t next = p->next_vblank_ns;
    for (int t = 0; t < K_MAX_THREADS; t++)
        if (p->th[t].state == TS_WAITING && p->th[t].wake_ns && p->th[t].wake_ns < next) next = p->th[t].wake_ns;
    return next;
}

psp_run psp_run_steps(psp *p, uint64_t max_steps)
{
    alg_cpu *c = p->cpu;
    uint64_t end = c->steps + max_steps, idle_since = p->vblanks;
    p->stop_import = -1;
    for (;;) {
        uint64_t before, slice, next;
        if (p->stop_msg[0]) return PSP_RUN_HLE_STOP;
        if (p->vblank_limit && p->vblanks >= p->vblank_limit) return PSP_RUN_LIMIT;
        if (c->steps >= end) { c->stop = ALG_STOP_STEPS; return PSP_RUN_STOPPED; }
        if (p->cur < 0) k_reschedule(p);
        if (p->cur < 0) {
            bool alive = false;
            for (int t = 0; t < K_MAX_THREADS; t++) if (p->th[t].state == TS_READY || p->th[t].state == TS_WAITING) alive = true;
            if (!alive) return PSP_RUN_EXITED;
            if (p->vblanks - idle_since > 60u * 60u) return PSP_RUN_DEADLOCK;   /* a minute of nothing */
            p->now_ns = next_event_ns(p);
            events(p);
            if (p->stop_msg[0]) return PSP_RUN_HLE_STOP;
            continue;
        }
        idle_since = p->vblanks;
        next = next_event_ns(p);
        slice = next > p->now_ns ? psp_steps_for_ns(p, next - p->now_ns) + 1 : 1;
        if (slice > end - c->steps) slice = end - c->steps;
        if (slice > 200000) slice = 200000;
        before = c->steps;
        c->stop = ALG_RUNNING;
        alg_run(c, slice);
        psp_advance(p, c->steps - before);
        if (c->stop == ALG_STOP_SYSCALL) {
            if (!psp_dispatch(p, c->stop_arg)) {
                if (p->stop_import >= 0) return PSP_RUN_UNIMPLEMENTED;
                if (p->stop_msg[0]) return PSP_RUN_HLE_STOP;
                return PSP_RUN_STOPPED;
            }
        } else if (c->stop != ALG_STOP_STEPS) {
            return p->stop_msg[0] ? PSP_RUN_HLE_STOP : PSP_RUN_STOPPED;
        }
        c->stop = ALG_RUNNING;
        events(p);
        k_reschedule(p);
    }
}

/* ---- reports ---- */

static bool peek32(const alg_cpu *c, uint32_t a, uint32_t *v)
{
    uint32_t m = a & 0x1FFFFFFFu;
    const uint8_t *pg = c->page[m >> ALG_PAGE_BITS];
    if (!pg || (a & 3)) return false;
    pg += m & 0xFFFFu;
    *v = (uint32_t)pg[0] | (uint32_t)pg[1] << 8 | (uint32_t)pg[2] << 16 | (uint32_t)pg[3] << 24;
    return true;
}

static void line(const alg_cpu *c, uint32_t pc, uint32_t base, FILE *out, const char *mark)
{
    uint32_t inst;
    char text[96];
    if (!peek32(c, pc, &inst)) { fprintf(out, "  %s %08X  (not mapped)\n", mark, pc); return; }
    alg_disasm(inst, pc, text, sizeof text);
    fprintf(out, "  %s %08X (+%06X)  %08X  %s\n", mark, pc, pc - base, inst, text);
}

/* The user partition's blocks by address (the module, the game's own heaps, the thread stacks
   from the top down), what is free and the largest free stretch: where a "no memory" comes from. */
static void report_memory(const psp *p, FILE *out)
{
    uint32_t at = p->heap_lo, used = 0, largest = 0;
    int nblocks = 0;
    fprintf(out, "\nmemory (user partition 0x%08X-0x%08X):\n", p->heap_lo, p->heap_hi);
    for (;;) {
        int next = -1;
        for (int j = 1; j < K_MAX_OBJS; j++)
            if (p->obj[j].type == KO_BLOCK && p->obj[j].addr >= at && (next < 0 || p->obj[j].addr < p->obj[next].addr)) next = j;
        if (next < 0) break;
        if (p->obj[next].addr - at > largest) largest = p->obj[next].addr - at;
        fprintf(out, "  %08X-%08X  %7u KiB  %s\n", p->obj[next].addr, p->obj[next].addr + p->obj[next].size,
                p->obj[next].size >> 10, p->obj[next].name);
        used += p->obj[next].size;
        nblocks++;
        at = p->obj[next].addr + p->obj[next].size;
    }
    if (p->heap_hi - at > largest) largest = p->heap_hi - at;
    fprintf(out, "  %d blocks, %u KiB used, %u KiB free, the largest free stretch %u KiB\n", nblocks, used >> 10,
            (p->heap_hi - p->heap_lo - used) >> 10, largest >> 10);
}

void psp_report(const psp *p, psp_run why, FILE *out)
{
    static const char *const states[] = {"free", "dormant", "ready", "running", "waiting"};
    static const char *const waits[] = {"", "sleep", "delay", "thread end", "semaphore", "event flag", "mutex",
                                        "lw mutex", "vblank", "audio", "io", "umd", "ge"};
    const alg_cpu *c = p->cpu;
    unsigned n;
    fprintf(out, "steps:   %llu instructions, %llu system calls, %llu vblanks (%.2f s of PSP time), %llu frames shown\n",
            (unsigned long long)c->steps, (unsigned long long)p->syscalls, (unsigned long long)p->vblanks,
            (double)p->now_ns / 1e9, (unsigned long long)p->frames);
    switch (why) {
    case PSP_RUN_EXITED: fprintf(out, "stopped: the game exited (no thread left)\n"); break;
    case PSP_RUN_DEADLOCK: fprintf(out, "stopped: every thread has waited for a minute of PSP time with nothing to wake it\n"); break;
    case PSP_RUN_HLE_STOP: fprintf(out, "stopped: %s\n", p->stop_msg); break;
    case PSP_RUN_LIMIT: fprintf(out, "done:    ran its %llu vblanks\n", (unsigned long long)p->vblank_limit); break;
    case PSP_RUN_UNIMPLEMENTED: {
        const prx_import *im = &p->mod.imports[p->stop_import];
        const char *name = p->hle_name[p->stop_import];
        fprintf(out, "stopped: the game called %s (%s NID 0x%08X), which isn't written yet\n", name ? name : "an unnamed function", im->lib, im->nid);
        fprintf(out, "         args %08X %08X %08X %08X, called from 0x%08X (+%06X)\n", c->r[4], c->r[5], c->r[6], c->r[7],
                p->stop_ra - 8, p->stop_ra - 8 - p->mod.base);
        break;
    }
    default:
        fprintf(out, "stopped: %s", alg_stop_name(c->stop));
        if (c->stop == ALG_STOP_FAULT || c->stop == ALG_STOP_UNALIGNED) fprintf(out, " at address 0x%08X", c->stop_arg);
        if (c->stop == ALG_STOP_VFPU || c->stop == ALG_STOP_UNKNOWN) fprintf(out, " (word 0x%08X)", c->stop_arg);
        fprintf(out, "\n         at 0x%08X (+%06X)\n", c->stop_pc, c->stop_pc - p->mod.base);
        break;
    }
    fprintf(out, "\nthreads:\n");
    for (int t = 0; t < K_MAX_THREADS; t++) {
        const k_thread *th = &p->th[t];
        if (th->state == TS_FREE) continue;
        fprintf(out, "  %c %-24s prio %3d  %-8s %s", t == p->cur ? '>' : ' ', th->name, th->prio, states[th->state],
                th->state == TS_WAITING ? waits[th->wait] : "");
        if (th->state == TS_WAITING && th->wait_uid) fprintf(out, " (uid 0x%X)", (unsigned)th->wait_uid);
        fprintf(out, "  pc %08X\n", t == p->cur ? c->pc : th->ctx.pc);
    }
    report_memory(p, out);
    fprintf(out, "\nregisters (pc %08X, hi %08X, lo %08X, fcr31 %08X):\n", c->pc, c->hi, c->lo, c->fcr31);
    for (int i = 0; i < 32; i++)
        fprintf(out, "  %-4s %08X%s", alg_reg_names[i], c->r[i], i % 4 == 3 ? "\n" : "");
    fprintf(out, "\nlast instructions:\n");
    n = c->ring_pos < 24 ? c->ring_pos : 24;
    for (unsigned k = n; k > 0; k--) {
        uint32_t pc = c->ring[(c->ring_pos - k) & 63];
        line(c, pc, p->mod.base, out, k == 1 ? ">" : " ");
    }
}

static void fb_to_rgba(const uint8_t *s, uint32_t bpp, uint32_t fmt, uint8_t *d)
{
    uint32_t v = bpp == 4 ? (uint32_t)s[0] | (uint32_t)s[1] << 8 | (uint32_t)s[2] << 16 : (uint32_t)s[0] | (uint32_t)s[1] << 8;
    switch (fmt) {
    case 0: d[0] = (uint8_t)((v & 31) * 255 / 31); d[1] = (uint8_t)((v >> 5 & 63) * 255 / 63); d[2] = (uint8_t)((v >> 11 & 31) * 255 / 31); break;
    case 1: d[0] = (uint8_t)((v & 31) * 255 / 31); d[1] = (uint8_t)((v >> 5 & 31) * 255 / 31); d[2] = (uint8_t)((v >> 10 & 31) * 255 / 31); break;
    case 2: d[0] = (uint8_t)((v & 15) * 17); d[1] = (uint8_t)((v >> 4 & 15) * 17); d[2] = (uint8_t)((v >> 8 & 15) * 17); break;
    default: d[0] = (uint8_t)v; d[1] = (uint8_t)(v >> 8); d[2] = (uint8_t)(v >> 16); break;
    }
    d[3] = 255;
}

bool psp_frame_rgba_text(psp *p, uint8_t *out)
{
    uint32_t bpp = p->fb_format == 3 ? 4 : 2;
    const uint8_t *hd;
    if (!p->fb_addr || (hd = ge_hd_frame(p, p->fb_addr, (int)p->fb_width, (int)bpp)) == NULL) return false;
    for (int y = 0; y < 544; y++) {
        const uint8_t *row = hd + (size_t)y * p->fb_width * 2 * bpp;
        uint8_t *o = out + (size_t)y * 960 * 4;
        if (p->fb_format == 3) {   /* already RGBA: only the alpha */
            memcpy(o, row, 960 * 4);
            for (int x = 0; x < 960; x++) o[x * 4 + 3] = 255;
        } else {
            for (int x = 0; x < 960; x++) fb_to_rgba(row + (size_t)x * bpp, bpp, p->fb_format, o + (size_t)x * 4);
        }
    }
    return true;
}

bool psp_frame_rgba_hd(psp *p, uint8_t *out)
{
    uint8_t *one;
    if (psp_frame_rgba_text(p, out)) return true;
    one = malloc(480 * 272 * 4);   /* no sharp text: the 1x frame, each pixel 2 x 2 */
    if (!one || !psp_frame_rgba(p, one)) { free(one); return false; }
    for (int y = 0; y < 544; y++)
        for (int x = 0; x < 960; x++) memcpy(out + ((size_t)y * 960 + (size_t)x) * 4, one + ((size_t)(y / 2) * 480 + (size_t)(x / 2)) * 4, 4);
    free(one);
    return true;
}

bool psp_frame_rgba(const psp *p, uint8_t *out)
{
    uint32_t bpp = p->fb_format == 3 ? 4 : 2;
    const uint8_t *src;
    if (!p->fb_addr) return false;
    src = psp_ptr(p, p->fb_addr, p->fb_width * 271 * bpp + 480 * bpp);
    if (!src) return false;
    for (int y = 0; y < 272; y++) {
        for (int x = 0; x < 480; x++) {
            fb_to_rgba(src + ((size_t)y * p->fb_width + (size_t)x) * bpp, bpp, p->fb_format, out + ((size_t)y * 480 + (size_t)x) * 4);
        }
    }
    return true;
}
