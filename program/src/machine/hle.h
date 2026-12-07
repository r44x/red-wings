/* Shared by the host versions of the system libraries (machine/hle_*.c) and the kernel. */
#ifndef RW_MACHINE_HLE_H
#define RW_MACHINE_HLE_H

#include "core/log.h"
#include "machine/psp.h"

#include <string.h>

/* Kernel error codes (public SDK documentation and what the game checks: negative = error). */
#define KE_OK 0
#define KE_ERROR 0x80020001u
#define KE_NO_MEMORY 0x80020190u
#define KE_ILLEGAL_ATTR 0x80020191u
#define KE_ILLEGAL_ENTRY 0x80020192u
#define KE_ILLEGAL_PRIORITY 0x80020193u
#define KE_ILLEGAL_STACK_SIZE 0x80020194u
#define KE_UNKNOWN_UID 0x800200CBu
#define KE_UNKNOWN_THID 0x80020198u
#define KE_UNKNOWN_SEMID 0x80020199u
#define KE_UNKNOWN_EVFID 0x8002019Au
#define KE_UNKNOWN_CBID 0x800201A1u
#define KE_DORMANT 0x800201A2u
#define KE_NOT_DORMANT 0x800201A4u
#define KE_WAIT_TIMEOUT 0x800201A8u
#define KE_WAIT_CANCEL 0x800201A9u
#define KE_SEMA_ZERO 0x800201ADu
#define KE_SEMA_OVF 0x800201AEu
#define KE_EVF_COND 0x800201AFu
#define KE_EVF_ILPAT 0x800201B1u
#define KE_WAIT_DELETE 0x800201B5u
#define KE_ILLEGAL_COUNT 0x800201BDu
#define KE_MUTEX_LOCKED 0x800201C4u
#define KE_MUTEX_UNLOCKED 0x800201C5u
#define KE_LWMUTEX_LOCKED 0x800201CBu
#define KE_LWMUTEX_UNLOCKED 0x800201CCu
#define KE_CAN_NOT_WAIT 0x800201A7u
#define IO_ENOENT 0x80010002u
#define IO_EBADF 0x80010009u
#define IO_EMFILE 0x80010018u
#define IO_EINVAL 0x80010016u

#define ARG(n) (p->cpu->r[4 + (n)])
/* Calls that wait or act on the calling thread can't run inside an interrupt handler. */
#define NEED_THREAD() do { if (p->cur < 0 || p->in_call) { hle_ret(p, KE_CAN_NOT_WAIT); return; } } while (0)
static inline void hle_ret(psp *p, uint32_t v) { p->cpu->r[2] = v; }
static inline void hle_ret64(psp *p, uint64_t v) { p->cpu->r[2] = (uint32_t)v; p->cpu->r[3] = (uint32_t)(v >> 32); }

/* Host pointer to n bytes of guest memory (RAM, VRAM or scratchpad), NULL if not all inside. */
uint8_t *psp_ptr(const psp *p, uint32_t addr, uint32_t n);
uint32_t psp_r32(const psp *p, uint32_t addr);
void psp_w32(psp *p, uint32_t addr, uint32_t v);
void psp_w16(psp *p, uint32_t addr, uint32_t v);
void psp_w8(psp *p, uint32_t addr, uint32_t v);
/* A NUL-terminated guest string, copied (at most cap-1 characters); "" if unmapped. */
void psp_str(const psp *p, uint32_t addr, char *out, size_t cap);
/* Stops the run with a message (an unhandled case: precise, so it becomes the next task). */
void psp_stop(psp *p, const char *fmt, ...) RW_PRINTF(2, 3);

typedef struct { const char *name; psp_hle_fn fn; } hle_entry;

/* sceUtilitySavedata's work for the params at a (machine/hle_savedata.c): returns the result the
   dialog reports when it finishes. */
uint32_t savedata_run(psp *p, uint32_t a);
extern const hle_entry hle_kernel_table[], hle_io_table[], hle_misc_table[], hle_ge_table[], hle_sas_table[], hle_atrac_table[],
    hle_psmf_table[];

/* ---- kernel (machine/kernel.c) ---- */
int k_uid_index(const psp *p, uint32_t uid, k_obj_type type);   /* -1 if not that type */
uint32_t k_new_obj(psp *p, k_obj_type type, const char *name);  /* UID, 0 if full */
void k_free_obj(psp *p, uint32_t uid);
uint32_t k_thread_uid(int i);
int k_thread_index(const psp *p, uint32_t uid);                 /* -1 if not a thread */

/* Blocks the current thread: the scheduler picks another. wake_ns: absolute deadline or 0;
   timeout_ptr: a guest u32 of microseconds updated on wake (0 if none). */
void k_block(psp *p, k_wait w, int uid, uint64_t wake_ns, uint32_t timeout_ptr, bool cb);
/* Makes a waiting thread ready with v0 = result; it runs when the scheduler picks it. */
void k_wake(psp *p, int t, uint32_t result);
/* Picks the thread to run: the current one keeps the CPU unless a higher-priority one is ready. */
void k_reschedule(psp *p);
/* Re-checks every thread waiting on this object (after a signal, unlock or set). */
void k_recheck_waiters(psp *p, int uid);
/* Notifies a callback; it runs when its thread next waits with a ...CB call. */
void k_notify_callback(psp *p, uint32_t uid, int arg);
/* Runs pending callbacks of the current thread now (from a ...CB call). True if any ran. */
bool k_run_callbacks(psp *p);
/* Calls guest code (an interrupt handler, a callback, a GE callback) to its return. */
void k_call_guest(psp *p, uint32_t fn, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t sp);
uint64_t k_now_us(const psp *p);
uint32_t k_alloc(psp *p, uint32_t size, int type, uint32_t addr, const char *name); /* UID or error */
uint32_t k_create_thread(psp *p, const char *name, uint32_t entry, int prio, uint32_t stack_size, uint32_t attr);
void k_start_thread(psp *p, int t, uint32_t arglen, uint32_t argp);
void k_exit_thread(psp *p, int t, int32_t status);

/* Runs the host function behind a syscall code; false if the run must stop. */
bool psp_dispatch(psp *p, uint32_t code);

/* ---- devices ---- */
void io_close_all(psp *p);
/* The whole of a file on the disc ("disc0:/..."), malloc'd, its size in *size; NULL if absent. */
uint8_t *io_read_disc_file(psp *p, const char *path, size_t *size);
void ge_create(psp *p);
void ge_destroy(psp *p);
/* The 2x shadow of the framebuffer at addr when it is up to date (gpu/raster.h), else NULL. */
const uint8_t *ge_hd_frame(psp *p, uint32_t addr, int w, int bpp);
void sas_create(psp *p);
void sas_destroy(psp *p);
/* sceAudio (hle_misc.c): mixes a buffer of guest samples onto the timeline (see psp.h); gives the
   frames up to now to audio_out (each vblank). */
void audio_flush(psp *p);
void atrac_create(psp *p);
void atrac_destroy(psp *p);
void psmf_destroy(psp *p);   /* the movie player (machine/hle_psmf.c) */

#endif
