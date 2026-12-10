/* The PSP as the game sees it: memory map, the loaded module, the kernel (threads, objects,
   memory, time) and the system libraries (HLE: each imported function is host code, found by
   its name in machine/psp_nids.inc). Runs are deterministic: the clock advances with the
   instructions executed, never with the host's time. */
#ifndef RW_MACHINE_PSP_H
#define RW_MACHINE_PSP_H

#include "cpu/allegrex.h"
#include "formats/psp_disc.h"
#include "gpu/raster.h"
#include "machine/prx.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#define PSP_RAM_BASE 0x08000000u
#define PSP_RAM_SIZE (32u << 20)        /* PSP-1000 main memory; the game targets it */
#define PSP_USER_BASE 0x08800000u       /* the user partition (2) */
#define PSP_LOAD_BASE 0x08804000u       /* where the game's module is loaded */
#define PSP_VOLATILE_BASE 0x08400000u   /* 4 MiB lent by sceKernelVolatileMemTryLock */
#define PSP_VOLATILE_SIZE (4u << 20)
#define PSP_SCRATCH_BASE 0x00010000u    /* 16 KiB scratchpad */
#define PSP_VRAM_BASE 0x04000000u       /* 2 MiB of video memory */
#define PSP_VRAM_SIZE (2u << 20)

/* The machine's own syscall codes (below PRX_SYSCALL_BASE), and the trampolines in the kernel
   partition that use them. */
#define PSP_SC_THREAD_RETURN 0x0FFFu    /* a thread's entry function returned */
#define PSP_SC_CALL_RETURN 0x0FFEu      /* an interrupt handler or callback returned */
#define PSP_THREAD_RETURN_ADDR (PSP_RAM_BASE + 0x100u)
#define PSP_CALL_RETURN_ADDR (PSP_RAM_BASE + 0x110u)
#define PSP_INTR_STACK_TOP (PSP_RAM_BASE + 0x20000u)

#define PSP_CPU_MHZ_DEFAULT 222u        /* the clock at boot; one instruction a cycle */
#define PSP_VBLANK_NS 16683333u         /* 59.94 Hz */

#define K_MAX_THREADS 64
#define K_MAX_OBJS 1024
#define K_MAX_BLOCKS 256
#define K_MAX_FILES 64
#define K_MAX_SUBINTR 16

typedef enum {
    PSP_RUN_STOPPED = 0,   /* the CPU stopped: see cpu.stop */
    PSP_RUN_UNIMPLEMENTED, /* an imported function without a host version: see stop_import */
    PSP_RUN_EXITED,        /* the game exited, or every thread ended */
    PSP_RUN_DEADLOCK,      /* every thread waits on something that will never come */
    PSP_RUN_HLE_STOP,      /* a host function stopped the run: see stop_msg */
    PSP_RUN_LIMIT,         /* vblank_limit vblanks have passed */
} psp_run;

typedef enum {
    KO_FREE = 0, KO_SEMA, KO_EVENTFLAG, KO_MUTEX, KO_LWMUTEX, KO_CALLBACK, KO_BLOCK, KO_MODULE,
} k_obj_type;

typedef struct {
    k_obj_type type;
    char name[32];
    uint32_t attr;
    int32_t count, max;           /* sema count / mutex lock count; sema max */
    uint32_t bits;                /* event flag pattern */
    int owner;                    /* mutex / lwmutex owner thread index, -1 if free */
    uint32_t addr, size;          /* memory block; lwmutex work area; callback function */
    uint32_t arg;                 /* callback argument */
    int notify_count, notify_arg; /* callback: pending notifications */
    int cb_thread;                /* callback: the thread that created it */
} k_obj;

typedef enum { TS_FREE = 0, TS_DORMANT, TS_READY, TS_RUNNING, TS_WAITING } k_tstate;
typedef enum {
    W_NONE = 0, W_SLEEP, W_DELAY, W_THREADEND, W_SEMA, W_EVENTFLAG, W_MUTEX, W_LWMUTEX, W_VBLANK,
    W_AUDIO, W_IO, W_UMD, W_GE,
} k_wait;

typedef struct {
    uint32_t r[32], pc, npc, hi, lo, fcr31;
    uint32_t f[32];
    uint32_t v[128];
    uint32_t vctl[16];
} k_ctx;

typedef struct {
    k_tstate state;
    char name[32];
    uint32_t entry, attr, gp, stack, stack_size, stack_block;
    int prio, init_prio;
    k_ctx ctx;
    k_wait wait;
    int wait_uid;
    uint32_t wait_a, wait_b, wait_out;   /* count / bits, mode, out pointer */
    uint64_t wake_ns;                    /* delay end or timeout; 0 if none */
    uint32_t timeout_ptr;
    bool wait_cb;                        /* a ...CB wait: callbacks run while waiting */
    int32_t exit_status;
    int wakeup_count;
    uint64_t ready_seq;                  /* FIFO order among equal priorities */
} k_thread;

typedef struct {
    bool used;
    char path[128];
    int dev;                      /* 0 disc, 1 memory stick (host folder) */
    uint32_t lba, size;           /* disc file */
    uint64_t pos;
    FILE *host;
    int32_t async_result;         /* result of the last ...Async call */
    bool async_pending;
    bool is_dir;                  /* Dopen */
    int dir_index, dir_count;
    void *dir;                    /* the listing (hle_io.c) */
    bool closing;                 /* sceIoCloseAsync: freed by the wait */
} k_file;

typedef struct psp psp;
/* Host version of an imported function: arguments in a0-a3/t0-t3, result in v0 (v1). */
typedef void (*psp_hle_fn)(psp *p);

typedef struct gpu gpu;
struct sas;
struct atrac_state;
struct psmf_player;

#define PSP_MIX_FRAMES 65536u   /* 1.5 s: room for the buffers queued ahead */
#define PSP_AUDIO_RATE 44100u

struct psp {
    /* The CPU: cpu_own, or the recompiled module's own copy once one is loaded (recomp_load), so
       the generated code reaches every field at a fixed address. Never cache it across a load. */
    alg_cpu *cpu;
    alg_cpu cpu_own;
    uint8_t *ram, *vram, *scratch;
    prx_module mod;
    psp_hle_fn hle[PRX_MAX_IMPORTS];   /* per import, NULL if not written yet */
    const char *hle_name[PRX_MAX_IMPORTS];
    int stop_import;                   /* the import that stopped the run, -1 if none */
    uint32_t stop_ra;
    char stop_msg[200];
    uint64_t syscalls;

    /* the disc, read in place */
    psp_disc disc;
    bool have_disc;
    char ms_root[512];                 /* the memory stick's host folder (saves) */

    /* time */
    uint64_t now_ns;
    uint64_t ctrl_next;                /* the first vblank whose pad sample sceCtrlReadBufferPositive hasn't read */
    /* host time spent since the last vblank, for the slow-vblank log (slow_ns: 0 off; psp.c, vblank);
       the game window adds the time it showed the frame (prof_show_ns) and waited for the next vblank
       (prof_wait_ns, left out: only the work counts) */
    uint64_t slow_ns, prof_t0, prof_ge_ns, prof_io_ns, prof_io_bytes, prof_sd_ns, prof_at3_ns, prof_mix_ns, prof_steps, prof_native;
    uint64_t prof_show_ns, prof_wait_ns;
    uint64_t savedata_until;           /* the save-data utility was used lately: the vblank to which the window may
                                          run the game faster (game/game_window.c) */
    uint32_t cpu_mhz;                  /* the CPU clock the game set (scePower_469989AD): instructions per microsecond */
    uint64_t step_frac;                /* what psp_advance carries over: ns x MHz short of a whole ns */
    uint64_t next_vblank_ns;
    uint64_t vblanks;
    uint64_t seq;

    /* threads and objects */
    k_thread th[K_MAX_THREADS];
    int cur;                           /* running thread, -1 when idle */
    k_obj obj[K_MAX_OBJS];
    bool cb_notified;                  /* a callback may have notifications: else nothing scans for them */
    int in_call;                       /* >0 inside an interrupt handler or callback */
    struct { uint32_t handler, arg; bool enabled; } vblank_intr[K_MAX_SUBINTR];
    int switch_count;

    /* memory partition 2 */
    uint32_t heap_lo, heap_hi;
    bool volatile_locked;

    k_file files[K_MAX_FILES];
    uint32_t umd_callback;

    /* audio: 8 channels and the SRC channel (8). Each output buffer is placed on a 44.1 kHz
       timeline at the guest time it starts playing and mixed there (hle_misc.c); at each vblank
       the frames up to now go to audio_out, so the sound depends on guest time only. */
    struct { bool used; uint32_t samples, format, volume; uint64_t busy_until_ns; } audio[9];
    uint64_t audio_samples;            /* samples output, all channels */
    int32_t *mix;                      /* PSP_MIX_FRAMES stereo frames, indexed by frame % PSP_MIX_FRAMES */
    uint64_t mix_done;                 /* the first frame not yet given to audio_out */
    void (*audio_out)(const int16_t *stereo, uint32_t frames, uint32_t rate, void *user);
    void *audio_user;

    /* system dialogs (sceUtility...): 0 none, 1 starting, 2 visible, 3 finished, 4 closing */
    uint32_t util_loaded[64];   /* sceUtilityLoadModule: bit per module ID (0x000-0x7FF) */
    int dlg_status[8];
    uint32_t dlg_params[8];
    int dlg_updates[8];
    uint32_t dlg_result[8];     /* what common.result gets when the dialog finishes */
    /* the message dialog (sceUtilityMsgDialog): with a window to show it (msg_window), it waits for
       the player's answer (psp_msg_answer) instead of being confirmed at once */
    bool msg_window;
    int msg_waiting;            /* 0 no, 1 waiting to be shown, 2 shown (the window's state) */
    char msg_text[512];         /* UTF-8, as the game gave it (or the error's text) */
    bool msg_yesno, msg_default_no;
    uint32_t msg_button;        /* buttonPressed when it finishes: 1 Yes / OK, 2 No */

    /* display */
    uint32_t fb_addr, fb_width, fb_format;
    int disp_mode, disp_w, disp_h;
    uint64_t frames;

    /* input: the buttons held now (PSP_CTRL_* bits), analog stick */
    uint32_t buttons;
    uint8_t lx, ly;

    gpu *ge;
    struct sas *sas;   /* sceSasCore (machine/hle_sas.c) */
    struct atrac_state *atrac;   /* sceAtrac3plus (machine/hle_atrac.c) */
    struct psmf_player *psmf;    /* scePsmfPlayer (machine/hle_psmf.c) */
    bool skip_movies;            /* every movie ends as it starts (--skip-movies, scripted runs) */

    /* the frame hook: called at each vblank (screenshots, scripted input) */
    void (*on_vblank)(psp *p, void *user);
    void *on_vblank_user;
    bool trace_hle;
    uint64_t draw_from;      /* a developer switch: the GE draws no pixels before this vblank (faster) */
    int language;            /* the console's language: 0 Japanese, 1 English (pspsdk psputility_sysparam.h) */
    int enter_button;        /* the console's confirm button: 0 circle, 1 cross */
    uint64_t vblank_limit;   /* psp_run_steps returns PSP_RUN_LIMIT once this many vblanks passed (0: none) */
};

/* The guest's clock moves with its instructions, one a cycle at the clock the game set: at 333 MHz a
   vblank holds 5.55 million instructions, at 222 MHz 3.7 million. */
static inline void psp_advance(psp *p, uint64_t steps)
{
    uint64_t t = steps * 1000u + p->step_frac;
    p->now_ns += t / p->cpu_mhz;
    p->step_frac = t % p->cpu_mhz;
}

static inline uint64_t psp_steps_for_ns(const psp *p, uint64_t ns) { return ns * p->cpu_mhz / 1000u; }

psp *psp_create(void);
void psp_destroy(psp *p);
/* Loads the decrypted EBOOT.BIN, opens the disc (dump path, may be NULL), creates the first
   thread on module_start. ms_root: the host folder standing for the memory stick. */
/* The console the game runs on, from its PSP title ID: a Japanese release (third letter J, as NPJH50414)
   gets a Japanese console (Japanese, circle confirms), the others English with cross. */
void psp_set_region(psp *p, const char *title_id);
bool psp_load(psp *p, const uint8_t *elf, size_t n, const char *dump, const char *ms_root, char *err, size_t cap);
psp_run psp_run_steps(psp *p, uint64_t max_steps);
/* Where and why the run stopped: reason, threads, registers, the last instructions. */
void psp_report(const psp *p, psp_run why, FILE *out);
/* The displayed frame as 8-bit RGBA, 480x272 (out: 480*272*4 bytes). False if no framebuffer. */
bool psp_frame_rgba(const psp *p, uint8_t *out);
/* Sharp text: the game's text drawn again at 2x with this font (game/game_font.c; NULL: the game's
   own letters only). */
void psp_set_game_font(psp *p, const raster_font *font);
bool psp_game_font_on(const psp *p);
/* The displayed frame at 2x with its sharp text, 960x544 RGBA; false when it shows none (then
   psp_frame_rgba gives it, at 1x). */
bool psp_frame_rgba_text(psp *p, uint8_t *out);
/* The displayed frame at 960x544 RGBA: with its sharp text, else the 1x frame scaled up. */
bool psp_frame_rgba_hd(psp *p, uint8_t *out);
/* The message dialog's answer from the window (msg_waiting): 1 Yes / OK, 2 No. The dialog finishes
   at the game's next update. */
void psp_msg_answer(psp *p, uint32_t button);

#endif
