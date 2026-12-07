/* The kernel's model: objects with UIDs, threads on one CPU with priorities (lower number runs
   first, equal priorities in FIFO order), waits with timeouts, callbacks, interrupt handlers and
   the user memory partition. Behaviour from the public SDK documentation (pspthreadman.h,
   pspsysmem.h) and what the game does; see PCUP/knowledge/psp.md. */
#include "machine/hle.h"

#include "cpu/allegrex_ops.h"

#include <stdarg.h>
#include <stdio.h>

/* ---- guest memory for host functions ---- */

uint8_t *psp_ptr(const psp *p, uint32_t addr, uint32_t n)
{
    uint32_t a = addr & 0x1FFFFFFFu;
    if (a >= PSP_RAM_BASE && a - PSP_RAM_BASE <= PSP_RAM_SIZE && n <= PSP_RAM_SIZE - (a - PSP_RAM_BASE)) return p->ram + (a - PSP_RAM_BASE);
    if (a >= PSP_VRAM_BASE && a - PSP_VRAM_BASE <= PSP_VRAM_SIZE && n <= PSP_VRAM_SIZE - (a - PSP_VRAM_BASE)) return p->vram + (a - PSP_VRAM_BASE);
    if (a >= PSP_SCRATCH_BASE && a - PSP_SCRATCH_BASE <= 0x4000u && n <= 0x4000u - (a - PSP_SCRATCH_BASE)) return p->scratch + (a - PSP_SCRATCH_BASE);
    return NULL;
}

uint32_t psp_r32(const psp *p, uint32_t addr)
{
    const uint8_t *b = psp_ptr(p, addr, 4);
    return b ? (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24 : 0;
}

void psp_w32(psp *p, uint32_t addr, uint32_t v)
{
    uint8_t *b = psp_ptr(p, addr, 4);
    if (b) { b[0] = (uint8_t)v; b[1] = (uint8_t)(v >> 8); b[2] = (uint8_t)(v >> 16); b[3] = (uint8_t)(v >> 24); }
}

void psp_w16(psp *p, uint32_t addr, uint32_t v)
{
    uint8_t *b = psp_ptr(p, addr, 2);
    if (b) { b[0] = (uint8_t)v; b[1] = (uint8_t)(v >> 8); }
}

void psp_w8(psp *p, uint32_t addr, uint32_t v)
{
    uint8_t *b = psp_ptr(p, addr, 1);
    if (b) *b = (uint8_t)v;
}

void psp_str(const psp *p, uint32_t addr, char *out, size_t cap)
{
    size_t i = 0;
    if (!cap) return;
    while (addr && i + 1 < cap) {
        const uint8_t *b = psp_ptr(p, addr + (uint32_t)i, 1);
        if (!b || !*b) break;
        out[i++] = (char)*b;
    }
    out[i] = 0;
}

void psp_stop(psp *p, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    if (!p->stop_msg[0]) vsnprintf(p->stop_msg, sizeof p->stop_msg, fmt, ap);
    va_end(ap);
    if (!p->cpu->stop || p->cpu->stop == ALG_STOP_SYSCALL) p->cpu->stop = ALG_STOP_HOST;
}

/* ---- objects ---- */

#define UID_OBJ 0x1000u      /* object UIDs: UID_OBJ + index */
#define UID_THREAD 0x100u    /* thread UIDs: UID_THREAD + index */

uint32_t k_new_obj(psp *p, k_obj_type type, const char *name)
{
    for (int i = 1; i < K_MAX_OBJS; i++) {
        if (p->obj[i].type == KO_FREE) {
            memset(&p->obj[i], 0, sizeof p->obj[i]);
            p->obj[i].type = type;
            p->obj[i].owner = -1;
            snprintf(p->obj[i].name, sizeof p->obj[i].name, "%s", name ? name : "");
            return UID_OBJ + (uint32_t)i;
        }
    }
    psp_stop(p, "more than %d kernel objects", K_MAX_OBJS);
    return 0;
}

int k_uid_index(const psp *p, uint32_t uid, k_obj_type type)
{
    uint32_t i = uid - UID_OBJ;
    if (uid < UID_OBJ || i >= K_MAX_OBJS || p->obj[i].type != type) return -1;
    return (int)i;
}

void k_free_obj(psp *p, uint32_t uid)
{
    uint32_t i = uid - UID_OBJ;
    if (uid >= UID_OBJ && i < K_MAX_OBJS) p->obj[i].type = KO_FREE;
}

uint32_t k_thread_uid(int i) { return UID_THREAD + (uint32_t)i; }

int k_thread_index(const psp *p, uint32_t uid)
{
    uint32_t i = uid - UID_THREAD;
    if (uid == 0 && p->cur >= 0) return p->cur;   /* 0 = the calling thread */
    if (uid < UID_THREAD || i >= K_MAX_THREADS || p->th[i].state == TS_FREE) return -1;
    return (int)i;
}

uint64_t k_now_us(const psp *p) { return p->now_ns / 1000u; }

/* ---- memory partition 2 ---- */

/* type 0 lowest free address, 1 highest, 2 lowest at or above addr, 3 lowest aligned to addr,
   4 highest aligned to addr (3 and 4: seen in the game's heap set-up, Red-Wings +1FAF2C) */
static bool block_clash(const psp *p, uint32_t a, uint32_t size)
{
    for (int j = 1; j < K_MAX_OBJS; j++)
        if (p->obj[j].type == KO_BLOCK && a < p->obj[j].addr + p->obj[j].size && p->obj[j].addr < a + size) return true;
    return false;
}

uint32_t k_alloc(psp *p, uint32_t size, int type, uint32_t addr, const char *name)
{
    uint32_t best = 0, align = 0x100, min_addr = p->heap_lo;
    bool found = false, high = type == 1 || type == 4;
    if (type > 4) return KE_ILLEGAL_ATTR;
    if ((type == 3 || type == 4) && addr && !(addr & (addr - 1)) && addr > align) align = addr;
    if (type == 2) min_addr = addr > p->heap_lo ? addr : p->heap_lo;
    size = (size + 0xFFu) & ~0xFFu;
    if (!size) size = 0x100;
    if (size > p->heap_hi - p->heap_lo) return KE_NO_MEMORY;
    for (int pass = -1; pass < K_MAX_OBJS; pass++) {
        uint32_t cand;
        if (pass == -1) cand = high ? p->heap_hi - size : min_addr;
        else if (p->obj[pass].type == KO_BLOCK) {
            if (high) { if (p->obj[pass].addr < size) continue; cand = p->obj[pass].addr - size; }
            else cand = p->obj[pass].addr + p->obj[pass].size;
        } else continue;
        cand = high ? cand & ~(align - 1) : (cand + align - 1) & ~(align - 1);
        if (cand < min_addr || cand > p->heap_hi || p->heap_hi - cand < size) continue;
        if (block_clash(p, cand, size)) continue;
        if (!found || (high ? cand > best : cand < best)) { best = cand; found = true; }
    }
    if (!found) return KE_NO_MEMORY;
    {
        uint32_t uid = k_new_obj(p, KO_BLOCK, name);
        int i = k_uid_index(p, uid, KO_BLOCK);
        if (i < 0) return KE_NO_MEMORY;
        p->obj[i].addr = best;
        p->obj[i].size = size;
        return uid;
    }
}

/* ---- threads ---- */

static void save_ctx(const alg_cpu *c, k_ctx *x)
{
    memcpy(x->r, c->r, sizeof x->r);
    x->pc = c->pc; x->npc = c->npc; x->hi = c->hi; x->lo = c->lo; x->fcr31 = c->fcr31;
    memcpy(x->f, c->fpr.u, sizeof x->f);
    memcpy(x->v, c->v, sizeof x->v);
    memcpy(x->vctl, c->vctl, sizeof x->vctl);
}

static void load_ctx(alg_cpu *c, const k_ctx *x)
{
    memcpy(c->r, x->r, sizeof x->r);
    c->pc = x->pc; c->npc = x->npc; c->hi = x->hi; c->lo = x->lo; c->fcr31 = x->fcr31;
    memcpy(c->fpr.u, x->f, sizeof x->f);
    memcpy(c->v, x->v, sizeof x->v);
    memcpy(c->vctl, x->vctl, sizeof x->vctl);
}

uint32_t k_create_thread(psp *p, const char *name, uint32_t entry, int prio, uint32_t stack_size, uint32_t attr)
{
    int t = -1;
    uint32_t blk;
    for (int i = 0; i < K_MAX_THREADS; i++) if (p->th[i].state == TS_FREE) { t = i; break; }
    if (t < 0) { psp_stop(p, "more than %d threads", K_MAX_THREADS); return KE_NO_MEMORY; }
    if (prio < 1 || prio > 126) return KE_ILLEGAL_PRIORITY;
    if (stack_size < 0x200) return KE_ILLEGAL_STACK_SIZE;
    blk = k_alloc(p, stack_size, 1, 0, name);
    if (blk & 0x80000000u) return blk;
    k_thread *th = &p->th[t];
    memset(th, 0, sizeof *th);
    th->state = TS_DORMANT;
    snprintf(th->name, sizeof th->name, "%s", name);
    th->entry = entry;
    th->attr = attr;
    th->gp = p->mod.gp;
    th->prio = th->init_prio = prio;
    th->stack_block = blk;
    {
        int bi = k_uid_index(p, blk, KO_BLOCK);
        if (bi < 0) return KE_NO_MEMORY;   /* k_alloc just made it: can't happen */
        th->stack = p->obj[bi].addr;
        th->stack_size = p->obj[bi].size;
    }
    if (!(attr & 0x00100000u)) {   /* PSP_THREAD_ATTR_NO_FILLSTACK: the stack starts filled with 0xFF */
        uint8_t *s = psp_ptr(p, th->stack, th->stack_size);
        if (s) memset(s, 0xFF, th->stack_size);
    }
    psp_w32(p, th->stack, k_thread_uid(t));   /* the stack's first word holds the thread's UID */
    LOGD(SUB_MACHINE, "thread %s: entry 0x%08X prio %d stack 0x%08X+0x%X", name, entry, prio, th->stack, th->stack_size);
    return k_thread_uid(t);
}

void k_start_thread(psp *p, int t, uint32_t arglen, uint32_t argp)
{
    k_thread *th = &p->th[t];
    uint32_t sp = th->stack + th->stack_size - 0x100u;   /* the top 256 bytes: the thread's kernel area */
    k_ctx *x = &th->ctx;
    memset(x, 0, sizeof *x);
    x->r[26] = sp;                                      /* k0 */
    if (arglen && argp) {
        uint8_t *src = psp_ptr(p, argp, arglen), *dst;
        sp -= (arglen + 15) & ~15u;
        dst = psp_ptr(p, sp, arglen);
        if (src && dst) memmove(dst, src, arglen);
        x->r[5] = sp;
    }
    sp -= 64;
    x->r[4] = arglen;
    x->r[28] = th->gp;
    x->r[29] = sp;
    x->r[31] = PSP_THREAD_RETURN_ADDR;
    x->pc = th->entry;
    x->npc = th->entry + 4;
    th->state = TS_READY;
    th->wait = W_NONE;
    th->ready_seq = ++p->seq;
    th->prio = th->init_prio;
}

void k_exit_thread(psp *p, int t, int32_t status)
{
    k_thread *th = &p->th[t];
    th->state = TS_DORMANT;
    th->exit_status = status;
    th->wait = W_NONE;
    for (int i = 0; i < K_MAX_THREADS; i++)
        if (p->th[i].state == TS_WAITING && p->th[i].wait == W_THREADEND && p->th[i].wait_uid == (int)k_thread_uid(t))
            k_wake(p, i, (uint32_t)status);
    if (p->cur == t) p->cur = -1;
}

void k_block(psp *p, k_wait w, int uid, uint64_t wake_ns, uint32_t timeout_ptr, bool cb)
{
    k_thread *th;
    if (p->cur < 0 || p->in_call) {
        /* waiting inside an interrupt handler or callback can't be done */
        hle_ret(p, KE_CAN_NOT_WAIT);
        return;
    }
    th = &p->th[p->cur];
    save_ctx(p->cpu, &th->ctx);
    th->state = TS_WAITING;
    th->wait = w;
    th->wait_uid = uid;
    th->wake_ns = wake_ns;
    th->timeout_ptr = timeout_ptr;
    th->wait_cb = cb;
    th->ready_seq = ++p->seq;   /* order of arrival, for FIFO waits */
    p->cur = -1;
}

void k_wake(psp *p, int t, uint32_t result)
{
    k_thread *th = &p->th[t];
    if (th->timeout_ptr) {
        uint64_t left = th->wake_ns > p->now_ns ? (th->wake_ns - p->now_ns) / 1000u : 0;
        psp_w32(p, th->timeout_ptr, (uint32_t)left);
    }
    th->ctx.r[2] = result;
    th->state = TS_READY;
    th->wait = W_NONE;
    th->wake_ns = 0;
    th->timeout_ptr = 0;
    th->ready_seq = ++p->seq;
}

void k_reschedule(psp *p)
{
    int best = -1;
    if (p->in_call) return;
    for (int i = 0; i < K_MAX_THREADS; i++) {
        const k_thread *th = &p->th[i];
        if (th->state != TS_READY) continue;
        if (best < 0 || th->prio < p->th[best].prio || (th->prio == p->th[best].prio && th->ready_seq < p->th[best].ready_seq))
            best = i;
    }
    if (p->cur >= 0) {
        k_thread *cur = &p->th[p->cur];
        if (cur->state == TS_RUNNING) {
            if (best < 0 || p->th[best].prio >= cur->prio) return;
            save_ctx(p->cpu, &cur->ctx);
            cur->state = TS_READY;   /* keeps its place: it was preempted, not yielding */
        }
    }
    p->cur = best;
    if (best >= 0) {
        load_ctx(p->cpu, &p->th[best].ctx);
        p->th[best].state = TS_RUNNING;
        p->switch_count++;
    }
}

/* Threads waiting on uid, in the order they get it: by priority if the object says so
   (attr 0x100), else by arrival. */
static int next_waiter(const psp *p, int uid, bool by_prio, uint64_t after_seq_unused)
{
    int best = -1;
    (void)after_seq_unused;
    for (int i = 0; i < K_MAX_THREADS; i++) {
        const k_thread *th = &p->th[i];
        if (th->state != TS_WAITING || th->wait_uid != uid) continue;
        if (best < 0 || (by_prio && th->prio < p->th[best].prio) ||
            ((!by_prio || th->prio == p->th[best].prio) && th->ready_seq < p->th[best].ready_seq))
            best = i;
    }
    return best;
}

static bool evf_match(uint32_t bits, uint32_t want, uint32_t mode)
{
    return (mode & 1) ? (bits & want) != 0 : (bits & want) == want;
}

void k_recheck_waiters(psp *p, int uid)
{
    int oi = (int)((uint32_t)uid - UID_OBJ);
    k_obj *o;
    if ((uint32_t)uid < UID_OBJ || oi >= K_MAX_OBJS) return;
    o = &p->obj[oi];
    for (int guard = 0; guard < K_MAX_THREADS; guard++) {
        int t = -1;
        /* event flags: every matching waiter, in order; others: the first in line only */
        for (int i = 0; i < K_MAX_THREADS; i++) {
            k_thread *th = &p->th[i];
            if (th->state != TS_WAITING || th->wait_uid != uid) continue;
            if (o->type == KO_EVENTFLAG && evf_match(o->bits, th->wait_a, th->wait_b)) { t = i; break; }
        }
        if (o->type != KO_EVENTFLAG) t = next_waiter(p, uid, (o->attr & 0x100u) != 0, 0);
        if (t < 0) return;
        k_thread *th = &p->th[t];
        switch (o->type) {
        case KO_SEMA:
            if (o->count < (int32_t)th->wait_a) return;
            o->count -= (int32_t)th->wait_a;
            k_wake(p, t, 0);
            break;
        case KO_EVENTFLAG:
            if (th->wait_out) psp_w32(p, th->wait_out, o->bits);
            if (th->wait_b & 0x20u) o->bits = 0;
            else if (th->wait_b & 0x10u) o->bits &= ~th->wait_a;
            k_wake(p, t, 0);
            break;
        case KO_MUTEX:
            if (o->count > 0) return;
            o->owner = t;
            o->count = (int32_t)th->wait_a;
            k_wake(p, t, 0);
            break;
        case KO_LWMUTEX:
            if ((int32_t)psp_r32(p, o->addr) > 0) return;
            psp_w32(p, o->addr, th->wait_a);
            psp_w32(p, o->addr + 4, k_thread_uid(t));
            psp_w32(p, o->addr + 12, psp_r32(p, o->addr + 12) - 1);
            k_wake(p, t, 0);
            break;
        default:
            return;
        }
    }
}

/* ---- callbacks and guest calls ---- */

void k_call_guest(psp *p, uint32_t fn, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t sp)
{
    alg_cpu *c = p->cpu;
    k_ctx saved;
    alg_stop saved_stop = c->stop;
    uint32_t saved_arg = c->stop_arg, saved_stop_pc = c->stop_pc;
    save_ctx(c, &saved);
    c->r[4] = a0; c->r[5] = a1; c->r[6] = a2;
    c->r[29] = sp - 64;
    c->r[31] = PSP_CALL_RETURN_ADDR;
    c->r[28] = p->mod.gp;
    c->pc = fn;
    c->npc = fn + 4;
    p->in_call++;
    for (uint64_t budget = 0; budget < 200000000u;) {
        uint64_t before = c->steps;
        c->stop = ALG_RUNNING;
        alg_run(c, 1000000);
        budget += c->steps - before;
        p->now_ns += (c->steps - before) * PSP_NS_PER_STEP_X2 / 2;
        if (c->stop == ALG_STOP_STEPS) continue;
        if (c->stop == ALG_STOP_SYSCALL && c->stop_arg == PSP_SC_CALL_RETURN) break;
        if (c->stop == ALG_STOP_SYSCALL && psp_dispatch(p, c->stop_arg)) continue;
        if (c->stop != ALG_STOP_HOST) {
            char text[96];
            alg_stop why = c->stop;
            c->stop = ALG_RUNNING;
            alg_disasm(alg_rd32(c, c->stop_pc), c->stop_pc, text, sizeof text);
            c->stop = ALG_RUNNING;
            psp_stop(p, "inside a call of 0x%08X (interrupt handler or callback): %s at 0x%08X (%s), value 0x%08X",
                     fn, alg_stop_name(why), c->stop_pc, text, c->stop_arg);
        }
        break;
    }
    p->in_call--;
    {
        alg_stop keep = c->stop == ALG_STOP_HOST ? ALG_STOP_HOST : saved_stop;
        load_ctx(c, &saved);
        c->stop = keep;
        c->stop_arg = saved_arg;
        c->stop_pc = saved_stop_pc;
    }
}

void k_notify_callback(psp *p, uint32_t uid, int arg)
{
    int i = k_uid_index(p, uid, KO_CALLBACK);
    if (i < 0) return;
    p->obj[i].notify_count++;
    p->obj[i].notify_arg = arg;
    p->cb_notified = true;
}

bool k_run_callbacks(psp *p)
{
    bool ran = false;
    if (p->cur < 0 || p->in_call || !p->cb_notified) return false;
    for (int i = 1; i < K_MAX_OBJS; i++) {
        k_obj *o = &p->obj[i];
        if (o->type != KO_CALLBACK || !o->notify_count || o->cb_thread != p->cur) continue;
        int count = o->notify_count, arg = o->notify_arg;
        o->notify_count = 0;
        o->notify_arg = 0;
        LOGD(SUB_MACHINE, "callback %s(%d, %d)", o->name, count, arg);
        k_call_guest(p, o->addr, (uint32_t)count, (uint32_t)arg, o->arg, p->cpu->r[29]);
        ran = true;
    }
    return ran;
}
