/* sceDisplay, sceCtrl, sceImpose, sceRtc, scePower, sceOpenPSID, sceAudio, sceUtility and sceMpeg.
   Parameters from the public SDK documentation (pspdisplay.h, pspctrl.h, pspaudio.h,
   psputility*.h, psprtc.h, pspimpose.h). */
#include "machine/hle.h"
#include "core/thread.h"

#include <stdio.h>
#include <stdlib.h>

/* ---- sceDisplay ---- */

static void display_set_mode(psp *p)
{
    p->disp_mode = (int)ARG(0);
    p->disp_w = (int)ARG(1);
    p->disp_h = (int)ARG(2);
    hle_ret(p, 0);
}

static void display_set_frame_buf(psp *p)
{
    if (ARG(0) && ARG(2) > 3) { hle_ret(p, 0x80000107u); return; }   /* bad pixel format */
    p->fb_addr = ARG(0);
    p->fb_width = ARG(1);
    p->fb_format = ARG(2);
    p->frames++;
    hle_ret(p, 0);
}

static void display_get_frame_buf(psp *p)
{
    if (ARG(0)) psp_w32(p, ARG(0), p->fb_addr);
    if (ARG(1)) psp_w32(p, ARG(1), p->fb_width);
    if (ARG(2)) psp_w32(p, ARG(2), p->fb_format);
    hle_ret(p, 0);
}

static void wait_vblanks(psp *p, uint32_t n)
{
    NEED_THREAD();
    hle_ret(p, 0);
    k_run_callbacks(p);
    p->th[p->cur].wait_a = (uint32_t)p->vblanks + n;
    p->th[p->cur].wait_b = 0;
    k_block(p, W_VBLANK, 0, 0, 0, true);
}
static void display_wait_vblank_start_cb(psp *p) { wait_vblanks(p, 1); }
static void display_wait_vblank_start_multi_cb(psp *p) { wait_vblanks(p, ARG(0) ? ARG(0) : 1); }

/* 286 lines a frame */
static void display_get_accumulated_hcount(psp *p) { hle_ret(p, (uint32_t)(p->now_ns * 286u / PSP_VBLANK_NS)); }

/* ---- sceCtrl: SceCtrlData is timestamp, buttons, lx, ly, 6 reserved bytes ---- */

static void ctrl_set_sampling_cycle(psp *p) { hle_ret(p, 0); }
static void ctrl_set_sampling_mode(psp *p) { hle_ret(p, 0); }
static void ctrl_set_idle_cancel_threshold(psp *p) { hle_ret(p, 0); }

static void ctrl_fill(psp *p, uint32_t a, uint32_t count)
{
    if (count > 64) count = 64;
    for (uint32_t i = 0; i < count; i++, a += 16) {
        uint8_t *b = psp_ptr(p, a, 16);
        if (!b) break;
        memset(b, 0, 16);
        psp_w32(p, a, (uint32_t)k_now_us(p));
        psp_w32(p, a + 4, p->buttons);
        b[8] = p->lx ? p->lx : 128;
        b[9] = p->ly ? p->ly : 128;
    }
    hle_ret(p, count);
}

static void ctrl_peek_buffer_positive(psp *p) { ctrl_fill(p, ARG(0), ARG(1)); }

/* Read returns the newest sample (taken at each vblank) at once if it hasn't read it yet, and
   otherwise waits for the next one (pspctrl.h: Read blocks, Peek doesn't). Waiting every time cost
   the game a whole vblank each frame: it reads the pad between its vblank wait and drawing, and
   ran at 30 frames a second where it asks for 60 (half speed, 2026-12-08). */
static void ctrl_read_buffer_positive(psp *p)
{
    uint32_t a = ARG(0), n = ARG(1);
    ctrl_fill(p, a, n);
    if (p->cur < 0 || p->in_call) return;
    if (p->vblanks >= p->ctrl_next) {
        p->ctrl_next = p->vblanks + 1;
        return;
    }
    p->ctrl_next = p->vblanks + 2;   /* the next sample, which this read takes */
    p->th[p->cur].wait_a = (uint32_t)p->vblanks + 1;
    p->th[p->cur].wait_b = n;   /* the result once woken */
    k_block(p, W_VBLANK, 0, 0, 0, false);
}

/* ---- sceImpose: the console's language and confirm button (psp_set_region) ---- */

static void impose_get_language_mode(psp *p)
{
    if (ARG(0)) psp_w32(p, ARG(0), (uint32_t)p->language);
    if (ARG(1)) psp_w32(p, ARG(1), (uint32_t)p->enter_button);
    hle_ret(p, 0);
}
static void impose_set_language_mode(psp *p) { hle_ret(p, 0); }

/* ---- sceRtc: ScePspDateTime (year, month, day, hour, minute, second as u16; microsecond u32) ---- */

static void rtc_get_current_clock_local_time(psp *p)
{
    uint64_t us = k_now_us(p);
    uint32_t s = (uint32_t)(us / 1000000u), a = ARG(0);
    /* 2026-01-01 00:00:00 plus the run's time; a day is enough for a deep-test run */
    psp_w16(p, a, 2026);
    psp_w16(p, a + 2, 1);
    psp_w16(p, a + 4, 1 + s / 86400u);
    psp_w16(p, a + 6, s / 3600u % 24u);
    psp_w16(p, a + 8, s / 60u % 60u);
    psp_w16(p, a + 10, s % 60u);
    psp_w32(p, a + 12, (uint32_t)(us % 1000000u));
    hle_ret(p, 0);
}

/* ---- scePower, sceOpenPSID ---- */

static void power_register_callback(psp *p) { hle_ret(p, 0); }
static void power_get_cpu_clock_frequency_int(psp *p) { hle_ret(p, p->cpu_mhz); }
/* Unnamed in psplibdoc; the game calls it with (333, 333, 166) when scePowerGetCpuClockFrequencyInt
   isn't 333 (US 0x088F0FC4): scePowerSetClockFrequency's arguments (PLL, CPU, bus), so the CPU
   clock is the second. Kept at 222 the game's 60 fps frames didn't fit in a vblank and it ran at
   half speed (one frame every 2.2 vblanks on the world map). */
static void power_469989ad(psp *p)
{
    uint32_t cpu = ARG(1);
    LOGI(SUB_MACHINE, "scePower_469989AD(%u, %u, %u): CPU at %u MHz", ARG(0), ARG(1), ARG(2), cpu);
    if (cpu < 1 || cpu > 333) { hle_ret(p, 0x80000102u); return; }
    p->cpu_mhz = cpu;
    hle_ret(p, 0);
}

static void open_psid_get(psp *p)
{
    uint8_t *b = psp_ptr(p, ARG(0), 16);
    if (b) for (int i = 0; i < 16; i++) b[i] = (uint8_t)(0x10 + i);   /* a fixed console ID */
    hle_ret(p, 0);
}

/* ---- sceAudio: output paces the game (a buffer of n samples takes n / 44100 s). Each buffer is
   mixed onto the timeline at the frame where it starts playing (psp.h); volumes are 0..0x8000
   (pspaudio.h: PSP_AUDIO_VOLUME_MAX), format 0 stereo, 0x10 mono. ---- */

#define AUDIO_SRC 8

static uint64_t samples_ns(uint32_t n) { return (uint64_t)n * 1000000000u / 44100u; }
static uint64_t ns_frame(uint64_t ns) { return ns / 1000000000u * PSP_AUDIO_RATE + ns % 1000000000u * PSP_AUDIO_RATE / 1000000000u; }

static void audio_mix(psp *p, uint64_t start_ns, uint32_t addr, uint32_t n, bool mono, int32_t lv, int32_t rv)
{
    uint64_t f0 = ns_frame(start_ns);
    const uint8_t *src = psp_ptr(p, addr, n * (mono ? 2u : 4u));
    if (!src || !n) return;
    if (!p->mix && !(p->mix = calloc(PSP_MIX_FRAMES * 2u, sizeof *p->mix))) return;
    if (lv > 0x8000) lv = 0x8000;
    if (rv > 0x8000) rv = 0x8000;
    for (uint32_t i = 0; i < n; i++) {
        uint64_t f = f0 + i;
        int32_t l, r;
        if (f < p->mix_done) continue;                         /* already played */
        if (f - p->mix_done >= PSP_MIX_FRAMES) break;          /* too far ahead */
        if (mono) l = r = (int16_t)(src[2 * i] | src[2 * i + 1] << 8);
        else {
            l = (int16_t)(src[4 * i] | src[4 * i + 1] << 8);
            r = (int16_t)(src[4 * i + 2] | src[4 * i + 3] << 8);
        }
        p->mix[(f % PSP_MIX_FRAMES) * 2] += l * lv >> 15;
        p->mix[(f % PSP_MIX_FRAMES) * 2 + 1] += r * rv >> 15;
    }
}

void audio_flush(psp *p)
{
    uint64_t upto = ns_frame(p->now_ns);
    int16_t out[1024 * 2];
    if (!p->mix) { p->mix_done = upto; return; }
    while (p->mix_done < upto) {
        uint32_t n = 0;
        while (n < 1024 && p->mix_done + n < upto) {
            int32_t *m = &p->mix[((p->mix_done + n) % PSP_MIX_FRAMES) * 2];
            out[2 * n] = (int16_t)(m[0] < -32768 ? -32768 : m[0] > 32767 ? 32767 : m[0]);
            out[2 * n + 1] = (int16_t)(m[1] < -32768 ? -32768 : m[1] > 32767 ? 32767 : m[1]);
            m[0] = m[1] = 0;
            n++;
        }
        if (p->audio_out) p->audio_out(out, n, PSP_AUDIO_RATE, p->audio_user);
        p->mix_done += n;
    }
}

static void audio_ch_reserve(psp *p)
{
    int ch = (int)ARG(0);
    if (ch < 0) { for (int i = 7; i >= 0; i--) if (!p->audio[i].used) { ch = i; break; } }
    if (ch < 0 || ch > 7 || p->audio[ch].used) { hle_ret(p, 0x80260002u); return; }
    p->audio[ch].used = true;
    p->audio[ch].samples = ARG(1);
    p->audio[ch].format = ARG(2);
    p->audio[ch].busy_until_ns = 0;
    hle_ret(p, (uint32_t)ch);
}

static void audio_ch_release(psp *p)
{
    if (ARG(0) > 7 || !p->audio[ARG(0)].used) { hle_ret(p, 0x80260008u); return; }
    p->audio[ARG(0)].used = false;
    hle_ret(p, 0);
}

/* lv, rv: the volumes; buf: the samples */
static void audio_output(psp *p, int ch, bool blocking, uint32_t lv, uint32_t rv, uint32_t buf)
{
    uint64_t start;
    if (ch < 0 || ch > AUDIO_SRC || !p->audio[ch].used) { hle_ret(p, 0x80260008u); return; }
    start = p->audio[ch].busy_until_ns > p->now_ns ? p->audio[ch].busy_until_ns : p->now_ns;
    if (!blocking && start > p->now_ns) { hle_ret(p, 0x80260002u); return; }   /* still busy */
    if (buf) audio_mix(p, start, buf, p->audio[ch].samples, ch != AUDIO_SRC && p->audio[ch].format == 0x10, (int32_t)lv, (int32_t)rv);
    p->audio[ch].busy_until_ns = start + samples_ns(p->audio[ch].samples);
    p->audio_samples += p->audio[ch].samples;
    hle_ret(p, p->audio[ch].samples);
    /* a blocking output returns when the previous buffer has finished playing */
    if (blocking && start > p->now_ns) k_block(p, W_AUDIO, 0, start, 0, false);
}

static void audio_output_blocking(psp *p) { audio_output(p, (int)ARG(0), true, ARG(1), ARG(1), ARG(2)); }
static void audio_output_panned_blocking(psp *p) { audio_output(p, (int)ARG(0), true, ARG(1), ARG(2), ARG(3)); }
static void audio_output_panned(psp *p) { audio_output(p, (int)ARG(0), false, ARG(1), ARG(2), ARG(3)); }

static void audio_output2_reserve(psp *p)
{
    if (p->audio[AUDIO_SRC].used) { hle_ret(p, 0x80260002u); return; }
    p->audio[AUDIO_SRC].used = true;
    p->audio[AUDIO_SRC].samples = ARG(0);
    hle_ret(p, 0);
}

static void audio_output2_output_blocking(psp *p) { audio_output(p, AUDIO_SRC, true, ARG(0), ARG(0), ARG(1)); }

static void audio_change_channel_config(psp *p)
{
    if (ARG(0) > 7 || !p->audio[ARG(0)].used) { hle_ret(p, 0x80260008u); return; }
    p->audio[ARG(0)].format = ARG(1);
    hle_ret(p, 0);
}

static void audio_change_channel_volume(psp *p) { hle_ret(p, 0); }

static void audio_set_channel_data_len(psp *p)
{
    if (ARG(0) > 7 || !p->audio[ARG(0)].used) { hle_ret(p, 0x80260008u); return; }
    p->audio[ARG(0)].samples = ARG(1);
    hle_ret(p, 0);
}

static void audio_get_channel_rest_length(psp *p)
{
    uint32_t ch = ARG(0);
    if (ch > 7 || !p->audio[ch].used) { hle_ret(p, 0x80260008u); return; }
    hle_ret(p, p->audio[ch].busy_until_ns > p->now_ns ? (uint32_t)((p->audio[ch].busy_until_ns - p->now_ns) * 44100u / 1000000000u) : 0);
}

/* ---- sceUtility dialogs: each a small state machine ---- */

enum { DLG_SAVEDATA, DLG_MSG, DLG_OSK, DLG_SCREENSHOT, DLG_INSTALL };

/* The modules are host code: loading only records the ID. A second load of the same module returns
   0x80111102, which the game's module manager (+119864) waits for before it marks a module ready;
   unloading one that isn't loaded returns 0x80111103 (the code after it; not seen in use yet). */
static void utility_load_module(psp *p)
{
    uint32_t id = ARG(0) & 0x7FF, bit = 1u << (id & 31);
    if (p->util_loaded[id >> 5] & bit) { hle_ret(p, 0x80111102u); return; }
    p->util_loaded[id >> 5] |= bit;
    hle_ret(p, 0);
}

static void utility_unload_module(psp *p)
{
    uint32_t id = ARG(0) & 0x7FF, bit = 1u << (id & 31);
    if (!(p->util_loaded[id >> 5] & bit)) { hle_ret(p, 0x80111103u); return; }
    p->util_loaded[id >> 5] &= ~bit;
    hle_ret(p, 0);
}

static void dlg_get_status(psp *p, int d)
{
    int s = p->dlg_status[d];
    hle_ret(p, (uint32_t)s);
    if (s == 1) p->dlg_status[d] = 2;
    else if (s == 4) p->dlg_status[d] = 0;
}

static void dlg_shutdown(psp *p, int d)
{
    if (p->dlg_status[d] != 3) { hle_ret(p, 0x80110001u); return; }
    p->dlg_status[d] = 4;
    hle_ret(p, 0);
}

static void dlg_finish(psp *p, int d);

static void dlg_update(psp *p, int d)
{
    if (d == DLG_MSG && p->msg_waiting) {   /* shown in the window: it waits for the player */
        hle_ret(p, 0);
        return;
    }
    if (p->dlg_status[d] == 2 && ++p->dlg_updates[d] >= 2) {
        p->dlg_status[d] = 3;
        dlg_finish(p, d);
    }
    hle_ret(p, 0);
}

static void dlg_start(psp *p, int d)
{
    p->dlg_status[d] = 1;
    p->dlg_updates[d] = 0;
    p->dlg_params[d] = ARG(0);
}

#define SAVEDATA_BUSY_VBLANKS 40u   /* how long after a save-data call the game counts as busy with it */

/* The save-data utility does its work at the start (machine/hle_savedata.c) and reports it when
   the dialog finishes, after two updates like the others. */
static void savedata_init_start(psp *p)
{
    uint32_t r;
    if (p->dlg_status[DLG_SAVEDATA] != 0) { hle_ret(p, 0x80110004u); return; }   /* one at a time */
    p->savedata_until = p->vblanks + SAVEDATA_BUSY_VBLANKS;
    {
        uint64_t t0 = p->slow_ns ? rw_now_ns() : 0;
        r = savedata_run(p, ARG(0));
        if (t0) p->prof_sd_ns += rw_now_ns() - t0;
    }
    if (p->stop_msg[0]) return;
    dlg_start(p, DLG_SAVEDATA);
    p->dlg_result[DLG_SAVEDATA] = r;
    hle_ret(p, 0);
}

/* Every call notes that the game is busy with save data: Load Game asks for 4 files, each over 8
   polls three vblanks apart and 3 more polls between them (USA, 2026-12-09), so 40 vblanks span
   the gaps (SAVEDATA_BUSY_VBLANKS). */
static void savedata_get_status(psp *p)
{
    p->savedata_until = p->vblanks + SAVEDATA_BUSY_VBLANKS;
    dlg_get_status(p, DLG_SAVEDATA);
}
static void savedata_update(psp *p) { dlg_update(p, DLG_SAVEDATA); }
static void savedata_shutdown_start(psp *p) { dlg_shutdown(p, DLG_SAVEDATA); }

/* SceUtilityMsgDialogParams (pspsdk psputility_msgdialog.h): the common header (size 0x30, its
   result at 0x1C), then mode 0x34 (0 an error code, 1 a text), errorValue 0x38, message 0x3C (512
   bytes), options 0x23C (0x10 Yes / No buttons, 0x100 No focused first), buttonPressed 0x240 (1 Yes or
   OK, 2 No).
   Headless (no window), every dialog is answered at once as the player confirming it (Yes / OK), so
   the routes run the same every time. With the game window (msg_window) it waits until the window
   shows it and the player answers (psp_msg_answer). (The save screen's "error 0x80110327" and "Save
   data failed to load" before the first save to a slot no longer come: games/fixes.c.) */
static void msg_dialog_init_start(psp *p)
{
    uint32_t a = ARG(0), size = psp_r32(p, a), mode = psp_r32(p, a + 0x34), err = psp_r32(p, a + 0x38);
    uint32_t opts = size >= 0x240 ? psp_r32(p, a + 0x23C) : 0;
    if (mode == 0) snprintf(p->msg_text, sizeof p->msg_text, "An error has occurred.\n(error 0x%08X)", err);
    else psp_str(p, a + 0x3C, p->msg_text, sizeof p->msg_text);
    p->msg_yesno = mode != 0 && (opts & 0x10);
    p->msg_default_no = p->msg_yesno && (opts & 0x100);
    p->msg_button = 1;
    if (mode == 0) LOGI(SUB_MACHINE, "message dialog: error 0x%08X", err);
    else LOGI(SUB_MACHINE, "message dialog (options 0x%X): %s", opts, p->msg_text);
    if (p->msg_window) p->msg_waiting = 1;
    dlg_start(p, DLG_MSG);
    hle_ret(p, 0);
}

void psp_msg_answer(psp *p, uint32_t button)
{
    if (!p->msg_waiting) return;
    p->msg_button = button;
    p->msg_waiting = 0;
    LOGI(SUB_MACHINE, "message dialog: answered %s", button == 2 ? "No" : p->msg_yesno ? "Yes" : "OK");
}

static void dlg_finish(psp *p, int d)
{
    uint32_t a = p->dlg_params[d], size = psp_r32(p, a);
    psp_w32(p, a + 0x1C, p->dlg_result[d]);                   /* common.result */
    p->dlg_result[d] = 0;
    if (d == DLG_MSG && size >= 0x244) psp_w32(p, a + 0x240, p->msg_button);   /* buttonPressed */
}

static void msg_dialog_get_status(psp *p) { dlg_get_status(p, DLG_MSG); }
static void msg_dialog_update(psp *p) { dlg_update(p, DLG_MSG); }
static void msg_dialog_shutdown_start(psp *p) { dlg_shutdown(p, DLG_MSG); }
static void msg_dialog_abort(psp *p)
{
    if (p->dlg_status[DLG_MSG] == 2) p->dlg_status[DLG_MSG] = 3;
    p->msg_waiting = 0;   /* the window takes its page away */
    hle_ret(p, 0);
}

static void not_yet(psp *p, const char *what) { psp_stop(p, "%s(0x%08X) isn't written yet", what, ARG(0)); }
static void osk_init_start(psp *p) { not_yet(p, "sceUtilityOskInitStart"); }
static void osk_get_status(psp *p) { dlg_get_status(p, DLG_OSK); }
static void osk_update(psp *p) { dlg_update(p, DLG_OSK); }
static void osk_shutdown_start(psp *p) { dlg_shutdown(p, DLG_OSK); }
static void screenshot_init_start(psp *p) { not_yet(p, "sceUtilityScreenshotInitStart"); }
static void screenshot_get_status(psp *p) { dlg_get_status(p, DLG_SCREENSHOT); }
static void screenshot_update(psp *p) { dlg_update(p, DLG_SCREENSHOT); }
static void screenshot_shutdown_start(psp *p) { dlg_shutdown(p, DLG_SCREENSHOT); }
/* Data Install (the main menu's last entry) copies the disc's PGD-encrypted INSDIR/PAC1.BIN to
   ms0:/PSP/SAVEDATA/<id>Install/ so a PSP reads less from the UMD. Here the extracted disc already
   is the fast copy and the project holds no keys, so nothing is copied: the utility ends at once
   as if the player cancelled it (common.result 1): the game says "An error has occurred. Data Install
   cancelled." and returns to its menu, still reading USRDIR. A result of 0 isn't enough: the game then
   waits at "0 percent complete" for the progress a real install reports (US, +11C0AC reads +0x55C). */
static void install_init_start(psp *p)
{
    if (p->dlg_status[DLG_INSTALL] != 0) { hle_ret(p, 0x80110004u); return; }
    LOGI(SUB_MACHINE, "data install: not needed (the disc's files are read from the drive), answered as cancelled");
    dlg_start(p, DLG_INSTALL);
    p->dlg_result[DLG_INSTALL] = 1;
    hle_ret(p, 0);
}
static void install_get_status(psp *p) { dlg_get_status(p, DLG_INSTALL); }
static void install_update(psp *p) { dlg_update(p, DLG_INSTALL); }
static void install_shutdown_start(psp *p) { dlg_shutdown(p, DLG_INSTALL); }
static void install_abort(psp *p) { p->dlg_status[DLG_INSTALL] = 3; hle_ret(p, 0); }

/* ---- sceMpeg (the movie player itself is machine/hle_psmf.c) ---- */

static void mpeg_init(psp *p) { hle_ret(p, 0); }

static void mpeg_finish(psp *p) { hle_ret(p, 0); }

const hle_entry hle_misc_table[] = {
    {"sceDisplaySetMode", display_set_mode},
    {"sceDisplaySetFrameBuf", display_set_frame_buf},
    {"sceDisplayGetFrameBuf", display_get_frame_buf},
    {"sceDisplayWaitVblankStartCB", display_wait_vblank_start_cb},
    {"sceDisplayWaitVblankStartMultiCB", display_wait_vblank_start_multi_cb},
    {"sceDisplayGetAccumulatedHcount", display_get_accumulated_hcount},
    {"sceCtrlSetSamplingCycle", ctrl_set_sampling_cycle},
    {"sceCtrlSetSamplingMode", ctrl_set_sampling_mode},
    {"sceCtrlSetIdleCancelThreshold", ctrl_set_idle_cancel_threshold},
    {"sceCtrlPeekBufferPositive", ctrl_peek_buffer_positive},
    {"sceCtrlReadBufferPositive", ctrl_read_buffer_positive},
    {"sceImposeGetLanguageMode", impose_get_language_mode},
    {"sceImposeSetLanguageMode", impose_set_language_mode},
    {"sceRtcGetCurrentClockLocalTime", rtc_get_current_clock_local_time},
    {"scePowerRegisterCallback", power_register_callback},
    {"scePowerGetCpuClockFrequencyInt", power_get_cpu_clock_frequency_int},
    {"scePower_469989AD", power_469989ad},
    {"sceOpenPSIDGetOpenPSID", open_psid_get},
    {"sceAudioChReserve", audio_ch_reserve},
    {"sceAudioChRelease", audio_ch_release},
    {"sceAudioOutputBlocking", audio_output_blocking},
    {"sceAudioOutputPannedBlocking", audio_output_panned_blocking},
    {"sceAudioOutputPanned", audio_output_panned},
    {"sceAudioOutput2Reserve", audio_output2_reserve},
    {"sceAudioOutput2OutputBlocking", audio_output2_output_blocking},
    {"sceAudioChangeChannelConfig", audio_change_channel_config},
    {"sceAudioChangeChannelVolume", audio_change_channel_volume},
    {"sceAudioSetChannelDataLen", audio_set_channel_data_len},
    {"sceAudioGetChannelRestLength", audio_get_channel_rest_length},
    {"sceUtilityLoadModule", utility_load_module},
    {"sceUtilityUnloadModule", utility_unload_module},
    {"sceUtilitySavedataInitStart", savedata_init_start},
    {"sceUtilitySavedataGetStatus", savedata_get_status},
    {"sceUtilitySavedataUpdate", savedata_update},
    {"sceUtilitySavedataShutdownStart", savedata_shutdown_start},
    {"sceUtilityMsgDialogInitStart", msg_dialog_init_start},
    {"sceUtilityMsgDialogGetStatus", msg_dialog_get_status},
    {"sceUtilityMsgDialogUpdate", msg_dialog_update},
    {"sceUtilityMsgDialogShutdownStart", msg_dialog_shutdown_start},
    {"sceUtilityMsgDialogAbort", msg_dialog_abort},
    {"sceUtilityOskInitStart", osk_init_start},
    {"sceUtilityOskGetStatus", osk_get_status},
    {"sceUtilityOskUpdate", osk_update},
    {"sceUtilityOskShutdownStart", osk_shutdown_start},
    {"sceUtilityScreenshotInitStart", screenshot_init_start},
    {"sceUtilityScreenshotGetStatus", screenshot_get_status},
    {"sceUtilityScreenshotUpdate", screenshot_update},
    {"sceUtilityScreenshotShutdownStart", screenshot_shutdown_start},
    {"sceUtilityGamedataInstallInitStart", install_init_start},
    {"sceUtilityGamedataInstallGetStatus", install_get_status},
    {"sceUtilityGamedataInstallUpdate", install_update},
    {"sceUtilityGamedataInstallShutdownStart", install_shutdown_start},
    {"sceUtilityGamedataInstallAbort", install_abort},
    {"sceMpegInit", mpeg_init},
    {"sceMpegFinish", mpeg_finish},
    {NULL, NULL},
};
