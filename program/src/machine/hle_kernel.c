/* ThreadManForUser, Kernel_Library, SysMemUserForUser, InterruptManager, LoadExecForUser,
   ModuleMgrForUser, UtilsForUser, sceSuspendForUser, StdioForUser: parameters and structures
   from the public SDK documentation (pspthreadman.h, pspsysmem.h, pspintrman.h, psputils.h). */
#include "machine/hle.h"

#include <stdio.h>

#define CUR (p->cur)

static uint64_t timeout_deadline(psp *p, uint32_t ptr)
{
    if (!ptr) return 0;
    return p->now_ns + (uint64_t)psp_r32(p, ptr) * 1000u + 1;
}

/* ---- threads ---- */

static void create_thread(psp *p)
{
    char name[32];
    psp_str(p, ARG(0), name, sizeof name);
    hle_ret(p, k_create_thread(p, name, ARG(1), (int)ARG(2), ARG(3), ARG(4)));
}

static void start_thread(psp *p)
{
    int t = k_thread_index(p, ARG(0));
    if (t < 0) { hle_ret(p, KE_UNKNOWN_THID); return; }
    if (p->th[t].state != TS_DORMANT) { hle_ret(p, KE_NOT_DORMANT); return; }
    k_start_thread(p, t, ARG(1), ARG(2));
    hle_ret(p, 0);
}

static void free_thread(psp *p, int t)
{
    k_free_obj(p, p->th[t].stack_block);
    p->th[t].state = TS_FREE;
}

static void exit_thread(psp *p) { NEED_THREAD(); k_exit_thread(p, CUR, (int32_t)ARG(0)); }

static void exit_delete_thread(psp *p)
{
    NEED_THREAD();

    int t = CUR;
    k_exit_thread(p, t, (int32_t)ARG(0));
    free_thread(p, t);
}

static void terminate_thread(psp *p)
{
    int t = k_thread_index(p, ARG(0));
    if (t < 0 || t == CUR) { hle_ret(p, KE_UNKNOWN_THID); return; }
    if (p->th[t].state == TS_DORMANT) { hle_ret(p, KE_DORMANT); return; }
    k_exit_thread(p, t, (int32_t)0x800201ACu);   /* "terminated" */
    hle_ret(p, 0);
}

static void delete_thread(psp *p)
{
    int t = k_thread_index(p, ARG(0));
    if (t < 0 || t == CUR) { hle_ret(p, KE_UNKNOWN_THID); return; }
    if (p->th[t].state != TS_DORMANT) { hle_ret(p, KE_NOT_DORMANT); return; }
    free_thread(p, t);
    hle_ret(p, 0);
}

static void get_thread_id(psp *p) { NEED_THREAD(); hle_ret(p, k_thread_uid(CUR)); }

static void get_thread_exit_status(psp *p)
{
    int t = k_thread_index(p, ARG(0));
    if (t < 0) { hle_ret(p, KE_UNKNOWN_THID); return; }
    hle_ret(p, p->th[t].state == TS_DORMANT ? (uint32_t)p->th[t].exit_status : KE_NOT_DORMANT);
}

static void refer_thread_status(psp *p)
{
    static const uint32_t status[] = {0, 16, 2, 1, 4};
    int t = k_thread_index(p, ARG(0));
    uint32_t a = ARG(1);
    const k_thread *th;
    uint8_t *b;
    if (t < 0) { hle_ret(p, KE_UNKNOWN_THID); return; }
    th = &p->th[t];
    b = psp_ptr(p, a, 0x68);
    if (!b) { hle_ret(p, KE_ERROR); return; }
    memset(b + 4, 0, 0x64);
    memcpy(b + 4, th->name, strlen(th->name));
    psp_w32(p, a + 36, th->attr);
    psp_w32(p, a + 40, status[th->state]);
    psp_w32(p, a + 44, th->entry);
    psp_w32(p, a + 48, th->stack);
    psp_w32(p, a + 52, th->stack_size);
    psp_w32(p, a + 56, th->gp);
    psp_w32(p, a + 60, (uint32_t)th->init_prio);
    psp_w32(p, a + 64, (uint32_t)th->prio);
    psp_w32(p, a + 68, th->state == TS_WAITING ? (uint32_t)th->wait : 0);
    psp_w32(p, a + 72, th->state == TS_WAITING ? (uint32_t)th->wait_uid : 0);
    psp_w32(p, a + 76, (uint32_t)th->wakeup_count);
    psp_w32(p, a + 80, (uint32_t)th->exit_status);
    hle_ret(p, 0);
}

static void change_current_thread_attr(psp *p)
{
    NEED_THREAD();

    p->th[CUR].attr = (p->th[CUR].attr & ~ARG(0)) | ARG(1);
    hle_ret(p, 0);
}

static void delay(psp *p, bool cb)
{
    NEED_THREAD();

    uint32_t us = ARG(0);
    hle_ret(p, 0);
    if (cb) k_run_callbacks(p);
    k_block(p, W_DELAY, 0, p->now_ns + (uint64_t)(us < 1 ? 1 : us) * 1000u, 0, cb);
}
static void delay_thread(psp *p) { delay(p, false); }
static void delay_thread_cb(psp *p) { delay(p, true); }

static void sleep_thread_cb(psp *p)
{
    NEED_THREAD();

    hle_ret(p, 0);
    k_run_callbacks(p);
    if (p->th[CUR].wakeup_count > 0) { p->th[CUR].wakeup_count--; return; }
    k_block(p, W_SLEEP, 0, 0, 0, true);
}

static void wakeup_thread(psp *p)
{
    int t = k_thread_index(p, ARG(0));
    if (t < 0) { hle_ret(p, KE_UNKNOWN_THID); return; }
    if (p->th[t].state == TS_WAITING && p->th[t].wait == W_SLEEP) k_wake(p, t, 0);
    else p->th[t].wakeup_count++;
    hle_ret(p, 0);
}

static void wait_thread_end(psp *p, bool cb)
{
    int t = k_thread_index(p, ARG(0));
    if (t < 0) { hle_ret(p, KE_UNKNOWN_THID); return; }
    if (cb) k_run_callbacks(p);
    if (p->th[t].state == TS_DORMANT) { hle_ret(p, (uint32_t)p->th[t].exit_status); return; }
    k_block(p, W_THREADEND, (int)k_thread_uid(t), timeout_deadline(p, ARG(1)), ARG(1), cb);
}
static void wait_thread_end_nocb(psp *p) { wait_thread_end(p, false); }
static void wait_thread_end_cb(psp *p) { wait_thread_end(p, true); }

static void get_system_time_low(psp *p) { hle_ret(p, (uint32_t)k_now_us(p)); }

/* ---- semaphores ---- */

static void create_sema(psp *p)
{
    char name[32];
    uint32_t uid;
    int i;
    psp_str(p, ARG(0), name, sizeof name);
    uid = k_new_obj(p, KO_SEMA, name);
    i = k_uid_index(p, uid, KO_SEMA);
    if (i < 0) { hle_ret(p, KE_NO_MEMORY); return; }
    p->obj[i].attr = ARG(1);
    p->obj[i].count = (int32_t)ARG(2);
    p->obj[i].max = (int32_t)ARG(3);
    hle_ret(p, uid);
}

static void wake_all_deleted(psp *p, uint32_t uid)
{
    for (int t = 0; t < K_MAX_THREADS; t++)
        if (p->th[t].state == TS_WAITING && p->th[t].wait_uid == (int)uid) k_wake(p, t, KE_WAIT_DELETE);
}

static void delete_obj(psp *p, k_obj_type type, uint32_t err)
{
    if (k_uid_index(p, ARG(0), type) < 0) { hle_ret(p, err); return; }
    wake_all_deleted(p, ARG(0));
    k_free_obj(p, ARG(0));
    hle_ret(p, 0);
}

static void delete_sema(psp *p) { delete_obj(p, KO_SEMA, KE_UNKNOWN_SEMID); }

static void signal_sema(psp *p)
{
    int i = k_uid_index(p, ARG(0), KO_SEMA);
    if (i < 0) { hle_ret(p, KE_UNKNOWN_SEMID); return; }
    if (p->obj[i].count + (int32_t)ARG(1) > p->obj[i].max) { hle_ret(p, KE_SEMA_OVF); return; }
    p->obj[i].count += (int32_t)ARG(1);
    hle_ret(p, 0);
    k_recheck_waiters(p, (int)ARG(0));
}

static void wait_sema_cb(psp *p)
{
    NEED_THREAD();

    int i = k_uid_index(p, ARG(0), KO_SEMA);
    int32_t need = (int32_t)ARG(1);
    if (i < 0) { hle_ret(p, KE_UNKNOWN_SEMID); return; }
    if (need <= 0 || need > p->obj[i].max) { hle_ret(p, KE_ILLEGAL_COUNT); return; }
    k_run_callbacks(p);
    if (p->obj[i].count >= need) { p->obj[i].count -= need; hle_ret(p, 0); return; }
    p->th[CUR].wait_a = (uint32_t)need;
    k_block(p, W_SEMA, (int)ARG(0), timeout_deadline(p, ARG(2)), ARG(2), true);
}

/* ---- event flags ---- */

static void create_event_flag(psp *p)
{
    char name[32];
    uint32_t uid;
    int i;
    psp_str(p, ARG(0), name, sizeof name);
    uid = k_new_obj(p, KO_EVENTFLAG, name);
    i = k_uid_index(p, uid, KO_EVENTFLAG);
    if (i < 0) { hle_ret(p, KE_NO_MEMORY); return; }
    p->obj[i].attr = ARG(1);
    p->obj[i].bits = ARG(2);
    hle_ret(p, uid);
}

static void delete_event_flag(psp *p) { delete_obj(p, KO_EVENTFLAG, KE_UNKNOWN_EVFID); }

static void set_event_flag(psp *p)
{
    int i = k_uid_index(p, ARG(0), KO_EVENTFLAG);
    if (i < 0) { hle_ret(p, KE_UNKNOWN_EVFID); return; }
    p->obj[i].bits |= ARG(1);
    hle_ret(p, 0);
    k_recheck_waiters(p, (int)ARG(0));
}

static void clear_event_flag(psp *p)
{
    int i = k_uid_index(p, ARG(0), KO_EVENTFLAG);
    if (i < 0) { hle_ret(p, KE_UNKNOWN_EVFID); return; }
    p->obj[i].bits &= ARG(1);
    hle_ret(p, 0);
}

static void wait_event_flag(psp *p)
{
    NEED_THREAD();

    int i = k_uid_index(p, ARG(0), KO_EVENTFLAG);
    uint32_t want = ARG(1), mode = ARG(2), out = ARG(3);
    k_obj *o;
    if (i < 0) { hle_ret(p, KE_UNKNOWN_EVFID); return; }
    o = &p->obj[i];
    if (!want) { hle_ret(p, KE_EVF_ILPAT); return; }
    if ((mode & 1) ? (o->bits & want) != 0 : (o->bits & want) == want) {
        if (out) psp_w32(p, out, o->bits);
        if (mode & 0x20u) o->bits = 0;
        else if (mode & 0x10u) o->bits &= ~want;
        hle_ret(p, 0);
        return;
    }
    p->th[CUR].wait_a = want;
    p->th[CUR].wait_b = mode;
    p->th[CUR].wait_out = out;
    k_block(p, W_EVENTFLAG, (int)ARG(0), timeout_deadline(p, ARG(4)), ARG(4), false);
}

/* ---- mutexes ---- */

static void create_mutex(psp *p)
{
    char name[32];
    uint32_t uid;
    int i;
    psp_str(p, ARG(0), name, sizeof name);
    uid = k_new_obj(p, KO_MUTEX, name);
    i = k_uid_index(p, uid, KO_MUTEX);
    if (i < 0) { hle_ret(p, KE_NO_MEMORY); return; }
    p->obj[i].attr = ARG(1);
    p->obj[i].count = (int32_t)ARG(2);
    p->obj[i].owner = ARG(2) ? CUR : -1;
    hle_ret(p, uid);
}

static void delete_mutex(psp *p) { delete_obj(p, KO_MUTEX, KE_UNKNOWN_UID); }

static void lock_mutex_cb(psp *p)
{
    NEED_THREAD();

    int i = k_uid_index(p, ARG(0), KO_MUTEX);
    int32_t n = (int32_t)ARG(1);
    k_obj *o;
    if (i < 0) { hle_ret(p, KE_UNKNOWN_UID); return; }
    o = &p->obj[i];
    if (n <= 0) { hle_ret(p, KE_ILLEGAL_COUNT); return; }
    k_run_callbacks(p);
    if (o->count == 0) { o->owner = CUR; o->count = n; hle_ret(p, 0); return; }
    if (o->owner == CUR) {
        if (o->attr & 0x200u) { o->count += n; hle_ret(p, 0); } else hle_ret(p, KE_MUTEX_LOCKED);
        return;
    }
    p->th[CUR].wait_a = (uint32_t)n;
    k_block(p, W_MUTEX, (int)ARG(0), timeout_deadline(p, ARG(2)), ARG(2), true);
}

static void unlock_mutex(psp *p)
{
    int i = k_uid_index(p, ARG(0), KO_MUTEX);
    k_obj *o;
    if (i < 0) { hle_ret(p, KE_UNKNOWN_UID); return; }
    o = &p->obj[i];
    if (o->count == 0 || o->owner != CUR) { hle_ret(p, KE_MUTEX_UNLOCKED); return; }
    o->count -= (int32_t)ARG(1);
    if (o->count < 0) o->count = 0;
    if (!o->count) o->owner = -1;
    hle_ret(p, 0);
    k_recheck_waiters(p, (int)ARG(0));
}

/* ---- lightweight mutexes: the state lives in the game's work area
   (lockLevel, lockThread, attr, numWaitThreads, uid) ---- */

static void create_lw_mutex(psp *p)
{
    char name[32];
    uint32_t wa = ARG(0), uid;
    int i;
    psp_str(p, ARG(1), name, sizeof name);
    uid = k_new_obj(p, KO_LWMUTEX, name);
    i = k_uid_index(p, uid, KO_LWMUTEX);
    if (i < 0) { hle_ret(p, KE_NO_MEMORY); return; }
    p->obj[i].addr = wa;
    p->obj[i].attr = ARG(2);
    psp_w32(p, wa, ARG(3));
    psp_w32(p, wa + 4, ARG(3) ? k_thread_uid(CUR) : 0);
    psp_w32(p, wa + 8, ARG(2));
    psp_w32(p, wa + 12, 0);
    psp_w32(p, wa + 16, uid);
    hle_ret(p, 0);
}

static void delete_lw_mutex(psp *p)
{
    uint32_t uid = psp_r32(p, ARG(0) + 16);
    if (k_uid_index(p, uid, KO_LWMUTEX) < 0) { hle_ret(p, KE_UNKNOWN_UID); return; }
    wake_all_deleted(p, uid);
    k_free_obj(p, uid);
    psp_w32(p, ARG(0) + 16, 0);
    hle_ret(p, 0);
}

static void lock_lw(psp *p, bool cb)
{
    NEED_THREAD();

    uint32_t wa = ARG(0), uid = psp_r32(p, wa + 16);
    int32_t n = (int32_t)ARG(1), level = (int32_t)psp_r32(p, wa);
    if (k_uid_index(p, uid, KO_LWMUTEX) < 0) { hle_ret(p, KE_UNKNOWN_UID); return; }
    if (n <= 0) { hle_ret(p, KE_ILLEGAL_COUNT); return; }
    if (cb) k_run_callbacks(p);
    if (level <= 0) {
        psp_w32(p, wa, (uint32_t)n);
        psp_w32(p, wa + 4, k_thread_uid(CUR));
        hle_ret(p, 0);
        return;
    }
    if (psp_r32(p, wa + 4) == k_thread_uid(CUR)) {
        if (psp_r32(p, wa + 8) & 0x200u) { psp_w32(p, wa, (uint32_t)(level + n)); hle_ret(p, 0); }
        else hle_ret(p, KE_LWMUTEX_LOCKED);
        return;
    }
    psp_w32(p, wa + 12, psp_r32(p, wa + 12) + 1);
    p->th[CUR].wait_a = (uint32_t)n;
    k_block(p, W_LWMUTEX, (int)uid, timeout_deadline(p, ARG(2)), ARG(2), cb);
}
static void lock_lw_mutex(psp *p) { lock_lw(p, false); }
static void lock_lw_mutex_cb(psp *p) { lock_lw(p, true); }

static void unlock_lw_mutex(psp *p)
{
    uint32_t wa = ARG(0), uid = psp_r32(p, wa + 16);
    int32_t level = (int32_t)psp_r32(p, wa);
    if (k_uid_index(p, uid, KO_LWMUTEX) < 0) { hle_ret(p, KE_UNKNOWN_UID); return; }
    if (level <= 0 || psp_r32(p, wa + 4) != k_thread_uid(CUR)) { hle_ret(p, KE_LWMUTEX_UNLOCKED); return; }
    level -= (int32_t)ARG(1);
    if (level <= 0) { level = 0; psp_w32(p, wa + 4, 0); }
    psp_w32(p, wa, (uint32_t)level);
    hle_ret(p, 0);
    if (!level) k_recheck_waiters(p, (int)uid);
}

/* ---- callbacks ---- */

static void create_callback(psp *p)
{
    char name[32];
    uint32_t uid;
    int i;
    psp_str(p, ARG(0), name, sizeof name);
    uid = k_new_obj(p, KO_CALLBACK, name);
    i = k_uid_index(p, uid, KO_CALLBACK);
    if (i < 0) { hle_ret(p, KE_NO_MEMORY); return; }
    p->obj[i].addr = ARG(1);
    p->obj[i].arg = ARG(2);
    p->obj[i].cb_thread = CUR;
    hle_ret(p, uid);
}

static void delete_callback(psp *p) { delete_obj(p, KO_CALLBACK, KE_UNKNOWN_CBID); }

/* ---- Kernel_Library ---- */

static void cpu_suspend_intr(psp *p) { hle_ret(p, 1); }   /* interrupts are taken between instructions only at events */
static void cpu_resume_intr(psp *p) { hle_ret(p, 0); }

static void kernel_memcpy(psp *p)
{
    uint8_t *d = psp_ptr(p, ARG(0), ARG(2)), *s = psp_ptr(p, ARG(1), ARG(2));
    if (d && s) memmove(d, s, ARG(2));
    else if (ARG(2)) psp_stop(p, "sceKernelMemcpy(0x%08X, 0x%08X, 0x%X) outside memory", ARG(0), ARG(1), ARG(2));
    hle_ret(p, ARG(0));
}

static void kernel_memset(psp *p)
{
    uint8_t *d = psp_ptr(p, ARG(0), ARG(2));
    if (d) memset(d, (int)(ARG(1) & 0xFF), ARG(2));
    else if (ARG(2)) psp_stop(p, "sceKernelMemset(0x%08X, 0x%X) outside memory", ARG(0), ARG(2));
    hle_ret(p, ARG(0));
}

/* ---- SysMemUserForUser ---- */

static void set_compiled_sdk_version(psp *p) { LOGI(SUB_MACHINE, "compiled SDK version 0x%08X", ARG(0)); hle_ret(p, 0); }
static void set_compiler_version(psp *p) { LOGI(SUB_MACHINE, "compiler version 0x%08X", ARG(0)); hle_ret(p, 0); }

static void alloc_partition_memory(psp *p)
{
    char name[32];
    psp_str(p, ARG(1), name, sizeof name);
    if (ARG(0) != 2 && ARG(0) != 6) { psp_stop(p, "sceKernelAllocPartitionMemory in partition %u (%s)", ARG(0), name); return; }
    hle_ret(p, k_alloc(p, ARG(3), (int)ARG(2), ARG(4), name));
    LOGD(SUB_MACHINE, "alloc %s: 0x%X bytes type %u -> 0x%08X", name, ARG(3), ARG(2), p->cpu->r[2]);
}

static void free_partition_memory(psp *p)
{
    if (k_uid_index(p, ARG(0), KO_BLOCK) < 0) { hle_ret(p, KE_UNKNOWN_UID); return; }
    k_free_obj(p, ARG(0));
    hle_ret(p, 0);
}

static void get_block_head_addr(psp *p)
{
    int i = k_uid_index(p, ARG(0), KO_BLOCK);
    hle_ret(p, i < 0 ? KE_UNKNOWN_UID : p->obj[i].addr);
}

static void kernel_printf(psp *p)
{
    char s[256];
    psp_str(p, ARG(0), s, sizeof s);
    LOGI(SUB_MACHINE, "game printf: %s", s);
    hle_ret(p, 0);
}

/* ---- InterruptManager: the vblank (30) sub-interrupts; others are named when used ---- */

#define INTR_VBLANK 30

static void register_sub_intr_handler(psp *p)
{
    if (ARG(0) != INTR_VBLANK || ARG(1) >= K_MAX_SUBINTR) {
        if (ARG(0) == 25) { hle_ret(p, 0); return; }   /* GE: its callbacks go through sceGeSetCallback */
        psp_stop(p, "sceKernelRegisterSubIntrHandler(%u, %u)", ARG(0), ARG(1));
        return;
    }
    p->vblank_intr[ARG(1)].handler = ARG(2);
    p->vblank_intr[ARG(1)].arg = ARG(3);
    hle_ret(p, 0);
}

static void release_sub_intr_handler(psp *p)
{
    if (ARG(0) == INTR_VBLANK && ARG(1) < K_MAX_SUBINTR) memset(&p->vblank_intr[ARG(1)], 0, sizeof p->vblank_intr[0]);
    hle_ret(p, 0);
}

static void enable_sub_intr(psp *p)
{
    if (ARG(0) == INTR_VBLANK && ARG(1) < K_MAX_SUBINTR) p->vblank_intr[ARG(1)].enabled = true;
    hle_ret(p, 0);
}

/* ---- LoadExecForUser, ModuleMgrForUser ---- */

static void exit_game(psp *p) { psp_stop(p, "the game called sceKernelExitGame"); }
static void register_exit_callback(psp *p) { hle_ret(p, 0); }   /* the exit callback runs only when the user quits */

static void load_exec(psp *p)
{
    char path[128];
    psp_str(p, ARG(0), path, sizeof path);
    psp_stop(p, "sceKernelLoadExec(\"%s\")", path);
}

static void load_module(psp *p)
{
    char path[128];
    uint32_t uid;
    psp_str(p, ARG(0), path, sizeof path);
    /* the movie libraries on the disc (the .prx files in USRDIR/module) are host code here: their imports
       resolve to the machine's versions, so loading them only gives an ID */
    uid = k_new_obj(p, KO_MODULE, path);
    LOGI(SUB_MACHINE, "sceKernelLoadModule(\"%s\") -> 0x%X (modelled, not loaded)", path, uid);
    hle_ret(p, uid);
}

static void start_module(psp *p)
{
    if (k_uid_index(p, ARG(0), KO_MODULE) < 0) { hle_ret(p, KE_UNKNOWN_UID); return; }
    if (ARG(3)) psp_w32(p, ARG(3), 0);   /* module_start's result */
    hle_ret(p, ARG(0));
}

static void stop_module(psp *p)
{
    if (ARG(3)) psp_w32(p, ARG(3), 0);
    hle_ret(p, 0);
}

static void unload_module(psp *p)
{
    if (k_uid_index(p, ARG(0), KO_MODULE) < 0) { hle_ret(p, KE_UNKNOWN_UID); return; }
    k_free_obj(p, ARG(0));
    hle_ret(p, ARG(0));   /* the module's ID: the game takes 0 or less as a failure (+119A28) */
}

static void get_module_id(psp *p) { hle_ret(p, 0x0F00u); }   /* the game's own module */

static void get_module_id_by_address(psp *p)
{
    hle_ret(p, ARG(0) >= p->mod.base && ARG(0) < p->mod.end ? 0x0F00u : 0x8002012Eu);
}

/* ---- UtilsForUser ---- */

static void dcache_any(psp *p) { hle_ret(p, 0); }   /* memory is coherent here */
static void set_gpo(psp *p) { hle_ret(p, 0); }

/* The clock starts at 2026-01-01 00:00:00 UTC, fixed, so runs repeat. */
#define BOOT_UNIX 1767225600u

static void libc_time(psp *p)
{
    uint32_t t = BOOT_UNIX + (uint32_t)(p->now_ns / 1000000000u);
    if (ARG(0)) psp_w32(p, ARG(0), t);
    hle_ret(p, t);
}

static void libc_gettimeofday(psp *p)
{
    uint64_t us = k_now_us(p);
    if (ARG(0)) { psp_w32(p, ARG(0), BOOT_UNIX + (uint32_t)(us / 1000000u)); psp_w32(p, ARG(0) + 4, (uint32_t)(us % 1000000u)); }
    hle_ret(p, 0);
}

static void libc_clock(psp *p) { hle_ret(p, (uint32_t)k_now_us(p)); }

/* ---- sceSuspendForUser ---- */

static void power_lock(psp *p) { hle_ret(p, 0); }
static void power_tick(psp *p) { hle_ret(p, 0); }

static void volatile_mem_try_lock(psp *p)
{
    if (p->volatile_locked) { hle_ret(p, 0x802B0200u); return; }
    p->volatile_locked = true;
    psp_w32(p, ARG(1), PSP_VOLATILE_BASE);
    psp_w32(p, ARG(2), PSP_VOLATILE_SIZE);
    hle_ret(p, 0);
}

static void volatile_mem_unlock(psp *p) { p->volatile_locked = false; hle_ret(p, 0); }

/* ---- StdioForUser: fixed descriptors, see hle_io.c ---- */

static void stdin_fd(psp *p) { hle_ret(p, 0); }
static void stdout_fd(psp *p) { hle_ret(p, 1); }
static void stderr_fd(psp *p) { hle_ret(p, 2); }

const hle_entry hle_kernel_table[] = {
    {"sceKernelCreateThread", create_thread},
    {"sceKernelStartThread", start_thread},
    {"sceKernelExitThread", exit_thread},
    {"sceKernelExitDeleteThread", exit_delete_thread},
    {"sceKernelTerminateThread", terminate_thread},
    {"sceKernelDeleteThread", delete_thread},
    {"sceKernelGetThreadId", get_thread_id},
    {"sceKernelGetThreadExitStatus", get_thread_exit_status},
    {"sceKernelReferThreadStatus", refer_thread_status},
    {"sceKernelChangeCurrentThreadAttr", change_current_thread_attr},
    {"sceKernelDelayThread", delay_thread},
    {"sceKernelDelayThreadCB", delay_thread_cb},
    {"sceKernelSleepThreadCB", sleep_thread_cb},
    {"sceKernelWakeupThread", wakeup_thread},
    {"sceKernelWaitThreadEnd", wait_thread_end_nocb},
    {"sceKernelWaitThreadEndCB", wait_thread_end_cb},
    {"sceKernelGetSystemTimeLow", get_system_time_low},
    {"sceKernelCreateSema", create_sema},
    {"sceKernelDeleteSema", delete_sema},
    {"sceKernelSignalSema", signal_sema},
    {"sceKernelWaitSemaCB", wait_sema_cb},
    {"sceKernelCreateEventFlag", create_event_flag},
    {"sceKernelDeleteEventFlag", delete_event_flag},
    {"sceKernelSetEventFlag", set_event_flag},
    {"sceKernelClearEventFlag", clear_event_flag},
    {"sceKernelWaitEventFlag", wait_event_flag},
    {"sceKernelCreateMutex", create_mutex},
    {"sceKernelDeleteMutex", delete_mutex},
    {"sceKernelLockMutexCB", lock_mutex_cb},
    {"sceKernelUnlockMutex", unlock_mutex},
    {"sceKernelCreateLwMutex", create_lw_mutex},
    {"sceKernelDeleteLwMutex", delete_lw_mutex},
    {"sceKernelLockLwMutex", lock_lw_mutex},
    {"sceKernelLockLwMutexCB", lock_lw_mutex_cb},
    {"sceKernelUnlockLwMutex", unlock_lw_mutex},
    {"sceKernelCreateCallback", create_callback},
    {"sceKernelDeleteCallback", delete_callback},
    {"sceKernelCpuSuspendIntr", cpu_suspend_intr},
    {"sceKernelCpuResumeIntr", cpu_resume_intr},
    {"sceKernelMemcpy", kernel_memcpy},
    {"sceKernelMemset", kernel_memset},
    {"sceKernelSetCompiledSdkVersion630_650", set_compiled_sdk_version},
    {"sceKernelSetCompilerVersion", set_compiler_version},
    {"sceKernelAllocPartitionMemory", alloc_partition_memory},
    {"sceKernelFreePartitionMemory", free_partition_memory},
    {"sceKernelGetBlockHeadAddr", get_block_head_addr},
    {"sceKernelPrintf", kernel_printf},
    {"sceKernelRegisterSubIntrHandler", register_sub_intr_handler},
    {"sceKernelReleaseSubIntrHandler", release_sub_intr_handler},
    {"sceKernelEnableSubIntr", enable_sub_intr},
    {"sceKernelExitGame", exit_game},
    {"sceKernelRegisterExitCallback", register_exit_callback},
    {"sceKernelLoadExec", load_exec},
    {"sceKernelLoadModule", load_module},
    {"sceKernelStartModule", start_module},
    {"sceKernelStopModule", stop_module},
    {"sceKernelUnloadModule", unload_module},
    {"sceKernelGetModuleId", get_module_id},
    {"sceKernelGetModuleIdByAddress", get_module_id_by_address},
    {"sceKernelDcacheWritebackAll", dcache_any},
    {"sceKernelDcacheWritebackRange", dcache_any},
    {"sceKernelDcacheWritebackInvalidateRange", dcache_any},
    {"sceKernelSetGPO", set_gpo},
    {"sceKernelLibcTime", libc_time},
    {"sceKernelLibcGettimeofday", libc_gettimeofday},
    {"sceKernelLibcClock", libc_clock},
    {"sceKernelPowerLock", power_lock},
    {"sceKernelPowerUnlock", power_lock},
    {"sceKernelPowerTick", power_tick},
    {"sceKernelVolatileMemTryLock", volatile_mem_try_lock},
    {"sceKernelVolatileMemUnlock", volatile_mem_unlock},
    {"sceKernelStdin", stdin_fd},
    {"sceKernelStdout", stdout_fd},
    {"sceKernelStderr", stderr_fd},
    {NULL, NULL},
};
