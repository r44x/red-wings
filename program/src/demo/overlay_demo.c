/* rw-overlay-demo: a magenta "game" in a window, where F1 (or L3+R3 on a gamepad) opens the overlay
   with the design boards' settings (tests/overlay_demo.json), to see how it looks and behaves: resize
   the window under 945 x 661 for the compact layout, plug in a controller for its prompts.
     rw-overlay-demo [--data <folder>]        the window; settings and demo saves in <folder>
                                               (default: overlay-demo next to the program)
     rw-overlay-demo --shot <options>         a screenshot instead (--shot --help)
     rw-overlay-demo --bench <frames> [--size WxH]   frame times, V-Sync off (closed, open, redrawn)
   Built in the build folder only, never copied to builds/. */
#include "core/fs.h"
#include "core/log.h"
#include "platform/input.h"
#include "platform/overlay_host.h"
#include "platform/overlay_shot.h"
#include "platform/window.h"
#include "ui/ui_text.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern const char rw_overlay_demo_json[];
extern const size_t rw_overlay_demo_json_len;

/* What the boards show for the things a real host finds at runtime. */
static const char *const fx_texts[] = {
    "save_folder=%LOCALAPPDATA%\\PenguinExplosion\\saves",
    "save_stats=3 saves found\\t\xC2\xB7  2.4 MB  \xC2\xB7  Last saved 5 Dec 2026, 14:18",
    NULL};
static const char *const fx_lists[] = {
    "display_modes=Desktop (2560 \xC3\x97 1440)|desktop;2560 \xC3\x97 1440|2560x1440;1920 \xC3\x97 1080|1920x1080;"
    "1280 \xC3\x97 720|1280x720",
    "refresh_rates=Display (144 Hz)|display;30 Hz|30;60 Hz|60;144 Hz|144",
    NULL};
static const char *const fx_pads[] = {"Xbox Wireless Controller|xbox", "DualSense Wireless Controller|playstation", NULL};

static void write_demo_save(const char *dir, const char *name, size_t size)
{
    char path[RW_PATH_MAX];
    FILE *f;
    if (!fs_join(path, dir, name) || fs_is_file(path)) return;
    f = fs_open(path, "wb");
    if (!f) return;
    for (size_t i = 0; i < size; i++) fputc((int)(i * 31 % 251), f);
    fclose(f);
}

static void draw_game(canvas *g)
{
    ui_type big = ui_type_of(UI_TITLE_700, 34, 1.2f), small = ui_type_of(UI_FONT_500, 16, 1.2f);
    const char *t1 = "Overlay demo", *t2 = "Press F1 (or L3 + R3 on a controller) to open the overlay";
    canvas_clear(g, ui_rgb(255, 0, 255));
    ui_text(g, &big, ((float)g->w - ui_text_width(&big, t1)) / 2, (float)g->h / 2 - 48, t1, ui_rgb(255, 255, 255));
    ui_text(g, &small, ((float)g->w - ui_text_width(&small, t2)) / 2, (float)g->h / 2 + 4, t2, ui_rgba(255, 255, 255, 220));
}

/* --bench: frame times with V-Sync off, for the overlay closed, open and still, open and drawn again
   every frame (the worst case: a rebind countdown or a held direction), and closed again; with what
   the overlay holds in memory after each. A short pause between them lets a tool sample the
   process's memory per phase (one line is printed as each phase ends). */
static void bench(canvas *game, int frames)
{
    static const char *const names[4] = {"closed", "open, still", "open, redrawn", "closed again"};
    int pw = 0, ph = 0;
    win_set_vsync(false);
    win_pixel_size(&pw, &ph);
    printf("window %dx%d, %d frames each\n", pw, ph, frames);
    fflush(stdout);
    for (int mode = 0; mode < 4; mode++) {
        double total = 0, worst = 0;
        if (mode == 1) ovh_open();
        if (mode == 3) overlay_close(ovh_overlay());
        for (int f = 0; f < frames && win_pump(); f++) {
            uint64_t t0 = SDL_GetTicksNS();
            double ms;
            ovh_tick();
            if (mode == 2) ovh_overlay()->dirty = true;
            ovh_present(game->px, game->w, game->h, true);
            ms = (double)(SDL_GetTicksNS() - t0) / 1e6;
            total += ms;
            if (ms > worst) worst = ms;
        }
        SDL_Delay(400);
        printf("%-14s average %6.2f ms, worst %6.2f ms, overlay holds %7.1f KB\n", names[mode], total / frames, worst,
               (double)ovh_memory_bytes() / 1024.0);
        fflush(stdout);
    }
}

int main(int argc, char **argv)
{
    char data[RW_PATH_MAX], ini[RW_PATH_MAX], saves[RW_PATH_MAX], stamp[RW_PATH_MAX], msg[256];
    const char *data_arg = NULL;
    int bench_frames = 0, win_w = 1280, win_h = 720;
    ovh_config cfg;
    canvas game;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--shot") == 0) {
            ovs_fixture fx = {fx_texts, fx_lists, fx_pads};
            return ovs_run(rw_overlay_demo_json, rw_overlay_demo_json_len, &fx, argc - i - 1, argv + i + 1);
        }
        if (strcmp(argv[i], "--data") == 0 && i + 1 < argc) data_arg = argv[++i];
        else if (strcmp(argv[i], "--bench") == 0 && i + 1 < argc) bench_frames = atoi(argv[++i]);
        else if (strcmp(argv[i], "--size") == 0 && i + 1 < argc && sscanf(argv[i + 1], "%dx%d", &win_w, &win_h) == 2) i++;
        else {
            fprintf(stderr, "usage: rw-overlay-demo [--data <folder>] [--size WxH] [--bench <frames>] | --shot <options>\n");
            return 2;
        }
    }
    if (data_arg) snprintf(data, sizeof data, "%s", data_arg);
    else if (!fs_exe_dir(data) || !fs_join(data, data, "overlay-demo")) return 1;
    if (!fs_join(ini, data, "overlay_demo.ini") || !fs_join(saves, data, "saves") || !fs_join(stamp, data, "build.ini")) return 1;
    fs_mkdirs(saves);
    log_open(data);
    /* something for the Saves tab to count, export and import */
    write_demo_save(saves, "slot1.sav", 819200);
    write_demo_save(saves, "slot2.sav", 819200);
    write_demo_save(saves, "settings.sav", 4096);
    if (!fs_is_file(stamp)) {
        FILE *f = fs_open(stamp, "wb");
        if (f) { fputs("done=1\n", f); fclose(f); }
    }

    if (!win_open("PCUP overlay demo", win_w, win_h, msg, sizeof msg)) {
        fprintf(stderr, "%s\n", msg);
        return 1;
    }
    memset(&cfg, 0, sizeof cfg);
    cfg.json = rw_overlay_demo_json;
    cfg.json_len = rw_overlay_demo_json_len;
    cfg.ini_path = ini;
    cfg.save_dir = saves;
    cfg.stamp_path = stamp;
    cfg.restart_argv = (const char *const *)argv;    /* the demo starts itself again */
    cfg.launcher_argv = (const char *const *)argv;
    if (!ovh_init(&cfg, msg, sizeof msg)) {
        fprintf(stderr, "overlay_demo.json: %s\n", msg);
        win_close();
        return 1;
    }
    win_set_event_hook(ovh_event);
    if (!canvas_init(&game, 640, 360)) return 1;
    draw_game(&game);
    if (bench_frames > 0) bench(&game, bench_frames);
    else while (win_pump() && ovh_request() != OVH_QUIT) {
        pad_state pad;
        input_read(&pad);   /* the "game" ignores its pad; F1 and L3+R3 are the overlay's */
        ovh_tick();
        ovh_present(game.px, game.w, game.h, true);
    }
    canvas_free(&game);
    ovh_shutdown();
    win_close();
    log_close();
    return 0;
}
