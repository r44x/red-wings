/* The game window: the PSP machine run in real time. Each turn of the loop runs the guest up to its
   next vblank (59.94 Hz), shows the displayed frame through the template's window (letterboxed by the
   GPU, the overlay over it), queues that vblank's sound and reads the buttons for the next one.
   The guest's clock only advances with its instructions (machine/psp.h), so the window paces it: a
   timer of one vblank per turn, nudged by up to 0.5% to keep the sound card's queue near its target,
   so picture and sound stay in step without either drifting. A slow turn is not caught up: the game
   slows down instead of skipping frames. While the game is busy with save data (the Load Game
   screen, saving), a turn runs FAST_SAVEDATA vblanks: the game only polls the utility then, three
   vblanks a poll, and Load Game's 1.6 s of polling takes 0.4 s. The extra vblanks' sound is dropped.
   Development switches: RW_GAME_SHOT=<file.bmp> saves the window at vblank RW_GAME_SHOT_AT (default
   600) and quits; RW_GAME_QUIT_AT=<vblank> quits there (timing runs, the log says how long a vblank
   took). */
#include "game/game_window.h"
#include "game/game_font.h"

#include "core/fs.h"
#include "core/log.h"
#include "core/paths.h"
#include "games/versions.h"
#include "launcher/launcher.h"
#include "machine/psp.h"
#include "platform/input.h"
#include "platform/overlay_host.h"
#include "platform/sound.h"
#include "platform/window.h"
#include "recomp/recomp.h"
#include "ui/choice_page.h"
#include "ui/ui_text.h"

#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern const char rw_overlay_json[];
extern const size_t rw_overlay_json_len;

/* The overlay's binding ids, in the order of input.h's IN_* actions, and the PSP_CTRL_* bit each
   one sets (pspsdk pspctrl.h). */
static const char *const bind_ids[INPUT_KEYS] = {"up", "down", "left", "right", "cross", "circle",
                                                 "square", "triangle", "l", "r", "start", "select"};
static const uint32_t ctrl_bits[INPUT_KEYS] = {0x0010, 0x0040, 0x0080, 0x0020, 0x4000, 0x2000,
                                               0x8000, 0x1000, 0x0100, 0x0200, 0x0008, 0x0001};

#define QUEUE_TARGET_MS 60.0   /* sound queued ahead: enough to ride out a slow turn */
#define FAST_SAVEDATA 4        /* vblanks a turn while the game is busy with save data */

typedef struct {
    psp *p;
    bool game_font;            /* sharp text: the game's text drawn again at 2x with the new fonts (video_game_font) */
    uint8_t *frame;            /* 960 x 544 RGBA at most */
    int fw, fh;
} game;

static game G;

static const char *setting(const char *key) { return overlay_value(ovh_overlay(), key); }

/* The controls as the overlay has them now (read again each time it closes). */
static void configure_input(void)
{
    const char *keys[INPUT_KEYS], *pads[INPUT_KEYS];
    char k[48], p[48];
    static char keyv[INPUT_KEYS][48], padv[INPUT_KEYS][48];
    for (int i = 0; i < INPUT_KEYS; i++) {
        snprintf(k, sizeof k, "p1_key_%s", bind_ids[i]);
        snprintf(p, sizeof p, "p1_pad_%s", bind_ids[i]);
        snprintf(keyv[i], sizeof keyv[i], "%s", setting(k));
        snprintf(padv[i], sizeof padv[i], "%s", setting(p));
        keys[i] = keyv[i];
        pads[i] = padv[i];
    }
    input_configure_names(keys, false);
    input_configure_pad(pads);
    input_set_device(setting("p1_device"));   /* one player: the device chosen for player 1 */
}

static void apply(void *user, const char *key, const char *value)
{
    (void)user;
    if (strcmp(key, "video_game_font") == 0) G.game_font = strcmp(value, "0") != 0;
}

static uint8_t *read_all(const char *path, size_t *n)
{
    int64_t size = fs_size(path);
    FILE *f;
    uint8_t *d;
    if (size <= 0 || size > (64 << 20)) return NULL;
    f = fs_open(path, "rb");
    if (!f) return NULL;
    d = malloc((size_t)size);
    if (d && fread(d, 1, (size_t)size, f) != (size_t)size) { free(d); d = NULL; }
    fclose(f);
    *n = (size_t)size;
    return d;
}

/* Loads the game and its recompiled code. */
static bool start(const game_args *a, char *rdir, size_t rcap, char *err, size_t cap)
{
    char ms[RW_PATH_MAX], rid[64], msg[300];
    size_t n = 0;
    uint8_t *elf = read_all(a->elf, &n);
    if (!elf) { snprintf(err, cap, "can't read %s", a->elf); return false; }
    fs_join(ms, paths_data_dir(), "memstick");
    fs_mkdirs(ms);
    G.p = psp_create();
    if (!G.p) { free(elf); snprintf(err, cap, "%s", "out of memory"); return false; }
    psp_set_region(G.p, a->title_id);
    if (!psp_load(G.p, elf, n, a->dump, ms, msg, sizeof msg)) {
        free(elf);
        snprintf(err, cap, "can't load the game: %s", msg);
        return false;
    }
    free(elf);
    rdir[0] = 0;
    if (recomp_paths(G.p, rdir, rcap, rid, sizeof rid) && recomp_load(G.p, rdir, msg, sizeof msg))
        LOGI(SUB_LAUNCHER, "%s: recompiled code from %s", a->title_id, rdir);
    else
        LOGW(SUB_LAUNCHER, "%s: no recompiled code, the interpreter runs the game (%s)", a->title_id, msg);
    G.p->audio_out = sound_push;
    return true;
}

static const char *stop_reason(psp_run why)
{
    switch (why) {
    case PSP_RUN_EXITED: return "The game ended.";
    case PSP_RUN_UNIMPLEMENTED: return "The game called a system function Red Wings doesn't have yet.";
    case PSP_RUN_DEADLOCK: return "The game stopped responding (every thread is waiting).";
    default: return "The game stopped.";
    }
}

/* Why the run stopped, in the log folder, for a bug report. */
static void report_stop(psp_run why)
{
    char path[RW_PATH_MAX], text[RW_PATH_MAX + 200];
    FILE *f;
    fs_join(path, paths_log_dir(), "game_stop.txt");
    f = fs_open(path, "wb");
    if (f) {
        psp_report(G.p, why, f);
        fclose(f);
    }
    LOGE(SUB_LAUNCHER, "the game stopped (%d): %s; see %s", (int)why, G.p->stop_msg[0] ? G.p->stop_msg : "", path);
    snprintf(text, sizeof text, "%s\n\nThe details are in %s.", stop_reason(why), path);
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Red Wings", text, (SDL_Window *)win_sdl_window());
}

/* The displayed frame: at 2x while it shows sharp text, else at 1x; NULL before the game shows one. */
static const uint8_t *frame(void)
{
    bool text = psp_frame_rgba_text(G.p, G.frame);
    G.fw = text ? 960 : 480;
    G.fh = text ? 544 : 272;
    if (text || psp_frame_rgba(G.p, G.frame)) return G.frame;
    return NULL;
}

/* The PSP's message dialog (machine/hle_misc.c) as a page over the game, in the overlay's look: the
   game's text, then Yes / No (No first when the game asks so; Back answers No) or OK. Japanese text
   is drawn in the overlay's fallback face (RW_UI_JAPANESE); a text no face can draw is confirmed at
   once, as before there was a page. */
static void message_page(void)
{
    psp *p = G.p;
    if (p->msg_waiting == 1) {
        static choice_list cl;
        memset(&cl, 0, sizeof cl);
        if (!ui_text_covers(UI_FONT_500, p->msg_text)) {
            LOGI(SUB_LAUNCHER, "message dialog: its text needs a font the overlay lacks, confirmed at once");
            psp_msg_answer(p, 1);
            return;
        }
        snprintf(cl.heading, sizeof cl.heading, "Message");
        snprintf(cl.message, sizeof cl.message, "%s", p->msg_text);
        if (p->msg_yesno) {
            cl.count = 2;
            snprintf(cl.title[0], sizeof cl.title[0], "Yes");
            snprintf(cl.title[1], sizeof cl.title[1], "No");
            cl.first = p->msg_default_no ? 1 : 0;
            cl.back = 1;
        } else {
            cl.count = 1;
            snprintf(cl.title[0], sizeof cl.title[0], "OK");
            cl.back = 0;
        }
        ovh_page_show(&cl);
        p->msg_waiting = 2;
    } else if (p->msg_waiting == 2) {
        int r = ovh_page_answer();
        if (r != CHOICE_NONE) psp_msg_answer(p, p->msg_yesno && r != 0 ? 2 : 1);
    } else if (ovh_page_shown()) {
        ovh_page_hide();   /* the game took its dialog away */
    }
}

static uint64_t env_u64(const char *name, uint64_t def)
{
    const char *v = getenv(name);
    return v && v[0] ? strtoull(v, NULL, 0) : def;
}

int game_window_run(const game_args *a)
{
    char err[400], rdir[RW_PATH_MAX], msg[256], launcher_data[RW_PATH_MAX];
    const char *launcher_cmd[5];
    const char *shot = getenv("RW_GAME_SHOT");
    uint64_t shot_at = env_u64("RW_GAME_SHOT_AT", 600), quit_at = env_u64("RW_GAME_QUIT_AT", 0);
    uint64_t next, work_ns = 0, worst_ns = 0, turns = 0, late = 0, over = 0, turn_ns = 0, fps_at = 0, fps_frames = 0;
    int fps_shown = -1;
    bool was_open = false;
    int rc = 0;
    ovh_config cfg;

    memset(&G, 0, sizeof G);
    G.frame = malloc(960 * 544 * 4);
    if (!G.frame || !start(a, rdir, sizeof rdir, err, sizeof err)) {
        LOGE(SUB_LAUNCHER, "%s: %s", a->title_id, G.frame ? err : "out of memory");
        psp_destroy(G.p);
        free(G.frame);
        return 1;
    }

    /* the window: twice the PSP's picture, larger on a display that scales */
    if (!win_open("Red Wings", 960, 544, msg, sizeof msg)) {
        LOGE(SUB_LAUNCHER, "%s", msg);
        psp_destroy(G.p);
        free(G.frame);
        return 1;
    }
    {
        float s = win_display_scale() / win_pixel_density();
        win_set_size((int)(960 * s), (int)(544 * s), 480, 272);
    }
    if (!sound_open(msg, sizeof msg)) LOGW(SUB_AUDIO, "%s", msg);

    memset(&cfg, 0, sizeof cfg);
    cfg.json = rw_overlay_json;
    cfg.json_len = rw_overlay_json_len;
    cfg.ini_path = launcher_config_path();
    {
        static char saves[RW_PATH_MAX];
        fs_join(saves, paths_data_dir(), "memstick");
        cfg.save_dir = saves;
    }
    cfg.stamp_path = a->stamp;
    cfg.restart_argv = launcher_argv();
    if (launcher_from_launcher()) {
        /* Back to Launcher: this program again, without --play, with the options it was given. Never
           "--data <paths_data_dir()>": in the repository layout that moves the built games to
           recompiled/generated, and the launcher would find nothing recompiled (launcher_gui.c, self_args). */
        int n = 0;
        launcher_cmd[n++] = launcher_argv()[0];
        if (paths_data_arg()) {
            snprintf(launcher_data, sizeof launcher_data, "%s", paths_data_arg());
            launcher_cmd[n++] = "--data";
            launcher_cmd[n++] = launcher_data;
        } else if (paths_is_portable()) {
            launcher_cmd[n++] = "--portable";
        }
        launcher_cmd[n] = NULL;
        cfg.launcher_argv = launcher_cmd;
    }
    cfg.project.apply = apply;
    if (!ovh_init(&cfg, msg, sizeof msg)) {
        LOGE(SUB_LAUNCHER, "overlay: %s", msg);
        sound_close();
        win_close();
        psp_destroy(G.p);
        free(G.frame);
        return 1;
    }
    win_set_event_hook(ovh_event);
    G.game_font = strcmp(setting("video_game_font"), "0") != 0;
    configure_input();
    psp_set_game_font(G.p, G.game_font ? game_font() : NULL);
    G.p->msg_window = true;   /* the PSP's messages wait for the player (message_page) */
    /* a development switch only, never on for players: RW_SLOW_MS logs each vblank whose work (the
       game, drawing, showing the frame) took longer than that many ms, 0 meaning one vblank (every
       frame that missed 60 fps), and why; without it nothing is timed or logged */
    if (getenv("RW_SLOW_MS")) {
        uint64_t ms = env_u64("RW_SLOW_MS", 0);
        G.p->slow_ns = ms ? ms * 1000000u : PSP_VBLANK_NS;
    }
    LOGI(SUB_LAUNCHER, "playing %s, sharp text %s", a->title_id, G.game_font ? "on" : "off");

    next = SDL_GetTicksNS();
    while (win_pump() && ovh_request() != OVH_QUIT) {
        pad_state pad;
        bool open;
        ovh_tick();
        input_read(&pad);
        open = ovh_is_open();
        if (open != was_open) {
            sound_set_paused(open);   /* the overlay pauses the game */
            if (!open) {
                configure_input();
                next = SDL_GetTicksNS();
                G.p->prof_t0 = 0;   /* the time the overlay was open isn't the next vblank's */
            }
            was_open = open;
        }
        turn_ns = 0;
        if (!open) {
            uint64_t t0 = SDL_GetTicksNS(), dt;
            psp_run why = PSP_RUN_LIMIT;
            uint32_t b = 0;
            message_page();
            if (ovh_page_shown()) memset(&pad, 0, sizeof pad);   /* the page has the input, the game none */
            for (int i = 0; i < INPUT_KEYS; i++)
                if (pad.buttons & (1u << i)) b |= ctrl_bits[i];
            if (b != G.p->buttons)
                LOGT(SUB_INPUT, "vblank %llu: buttons %04X (pad %03X)", (unsigned long long)G.p->vblanks, b, pad.buttons);
            G.p->buttons = b;
            /* the stick as 0..255 around 128; sceCtrl reads 0 as "no stick", so the far left is 1 */
            {
                int x = ((int)pad.lx + 32768) >> 8, y = ((int)pad.ly + 32768) >> 8;
                if (x != G.p->lx || y != G.p->ly)
                    LOGT(SUB_INPUT, "vblank %llu: stick %d,%d", (unsigned long long)G.p->vblanks, x, y);
                G.p->lx = (uint8_t)(x < 1 ? 1 : x);
                G.p->ly = (uint8_t)(y < 1 ? 1 : y);
            }
            if (psp_game_font_on(G.p) != G.game_font) psp_set_game_font(G.p, G.game_font ? game_font() : NULL);
            {
                int n = G.p->vblanks < G.p->savedata_until ? FAST_SAVEDATA : 1;
                for (int k = 0; k < n; k++) {
                    if (k == 1) G.p->audio_out = NULL;   /* the extra vblanks are silent */
                    G.p->vblank_limit = G.p->vblanks + 1;
                    why = psp_run_steps(G.p, UINT64_MAX / 2);
                    if (why != PSP_RUN_LIMIT) break;
                }
                G.p->audio_out = sound_push;
            }
            dt = SDL_GetTicksNS() - t0;
            work_ns += dt;
            if (dt > worst_ns) worst_ns = dt;
            turn_ns = dt;
            turns++;
            if (why != PSP_RUN_LIMIT) {
                ovh_present(frame(), G.fw, G.fh, false);
                report_stop(why);
                rc = 3;
                break;
            }
        }
        if (G.p->slow_ns) {
            uint64_t t1 = SDL_GetTicksNS(), shown;
            ovh_present(frame(), G.fw, G.fh, false);
            shown = SDL_GetTicksNS() - t1;
            G.p->prof_show_ns += shown;
            if (!open && turn_ns + shown > PSP_VBLANK_NS) over++;   /* a frame that missed 60 fps */
        } else {
            ovh_present(frame(), G.fw, G.fh, false);
        }
        /* the game's frame rate in the title, once a second: the frames it showed
           (sceDisplaySetFrameBuf), not the window's */
        {
            uint64_t now = SDL_GetTicksNS();
            if (fps_at == 0 || open) {
                fps_at = now;
                fps_frames = G.p->frames;
            } else if (now - fps_at >= 1000000000u) {
                int fps = (int)((double)(G.p->frames - fps_frames) * 1e9 / (double)(now - fps_at) + 0.5);
                if (fps != fps_shown) {
                    char title[64];
                    snprintf(title, sizeof title, "Red Wings - %d FPS", fps);
                    SDL_SetWindowTitle((SDL_Window *)win_sdl_window(), title);
                    fps_shown = fps;
                }
                fps_at = now;
                fps_frames = G.p->frames;
            }
        }
        if (shot && G.p->vblanks == shot_at) win_capture_next(shot);
        if (shot && G.p->vblanks == shot_at + 1) {
            LOGI(SUB_LAUNCHER, "RW_GAME_SHOT: %s %s", shot, win_capture_ok() ? "saved" : "FAILED");
            break;
        }
        if (quit_at && G.p->vblanks >= quit_at) break;

        /* pacing: one vblank a turn, slowed or hurried by up to 0.5% toward the sound queue's target */
        {
            double q = sound_queued_ms(), adj = q > 0 ? (q - QUEUE_TARGET_MS) / QUEUE_TARGET_MS * 0.005 : 0;
            uint64_t now;
            if (adj > 0.005) adj = 0.005;
            if (adj < -0.005) adj = -0.005;
            next += (uint64_t)((double)PSP_VBLANK_NS * (1.0 + adj));
            now = SDL_GetTicksNS();
            if (now < next) {
                SDL_DelayPrecise(next - now);
                if (G.p->slow_ns) G.p->prof_wait_ns += SDL_GetTicksNS() - now;   /* not work: left out of the slow-vblank log */
            } else if (now - next > 50000000u) {
                next = now;   /* far behind: carry on from here rather than rushing to catch up */
                late++;
            }
        }
    }

    if (turns && G.p->slow_ns)
        LOGI(SUB_LAUNCHER, "%llu vblanks: %.2f ms of work a vblank on average, %.2f ms at worst (a vblank is 16.68 ms); "
             "%llu over a vblank with the frame shown (missed 60 fps); %llu times far behind",
             (unsigned long long)turns, (double)work_ns / (double)turns / 1e6, (double)worst_ns / 1e6,
             (unsigned long long)over, (unsigned long long)late);
    if (G.p->cpu->native && rdir[0]) {
        int learned = recomp_save_hints(rdir);
        if (learned) LOGI(SUB_LAUNCHER, "%d new entry points for the next recompile", learned);
    }
    ovh_save();
    ovh_shutdown();
    sound_close();
    input_close();
    win_close();
    psp_destroy(G.p);
    free(G.frame);
    return rc;
}
