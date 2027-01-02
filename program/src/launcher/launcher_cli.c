/* The command line (rw --cli <command>). Every development tool goes here: scan, identify,
   verify, extract, boot (headless, with a report of where and why the game stopped, and
   screenshots), recompile, disasm ... The CLI prints; library code logs. */
#include "launcher/launcher.h"

#include "core/config.h"
#include "core/fs.h"
#include "core/log.h"
#include "core/paths.h"
#include "core/thread.h"
#include "formats/h264.h"
#include "formats/psmf.h"
#include "formats/psp_disc.h"
#include "formats/psp_elf.h"
#include "game/game_font.h"
#include "games/library.h"
#include "launcher/launcher_ui.h"
#include "platform/overlay_shot.h"
#include "core/png.h"
#include "cpu/allegrex_ops.h"
#include "machine/psp.h"
#include "recomp/recomp.h"

#include <stdlib.h>

#include <stdio.h>
#include <string.h>

static bool remembered_portable;
static char remembered_data[RW_PATH_MAX];
static char config_path[RW_PATH_MAX];
static const char *const *saved_argv;

extern const char rw_overlay_json[];
extern const size_t rw_overlay_json_len;

void launcher_remember_argv(int argc, char **argv)
{
    (void)argc;
    saved_argv = (const char *const *)argv;   /* argv[argc] is NULL, as C promises */
}

const char *const *launcher_argv(void) { return saved_argv; }

static bool from_launcher;

void launcher_set_from_launcher(bool on) { from_launcher = on; }
bool launcher_from_launcher(void) { return from_launcher; }

void launcher_remember_args(bool portable, const char *data_dir)
{
    remembered_portable = portable;
    snprintf(remembered_data, sizeof remembered_data, "%s", data_dir ? data_dir : "");
}

const char *launcher_config_path(void)
{
    if (!config_path[0]) fs_join(config_path, paths_data_dir(), "rw.ini");
    return config_path;
}

void launcher_games_dir(const char *override, char *out, size_t cap)
{
    config c;
    const char *set;
    if (override && override[0]) { snprintf(out, cap, "%s", override); return; }
    config_init(&c);
    config_load(&c, launcher_config_path());
    set = config_get(&c, "games_dir", "");
    if (set[0]) { snprintf(out, cap, "%s", set); config_free(&c); return; }
    config_free(&c);
    if (paths_games_dir()) { snprintf(out, cap, "%s", paths_games_dir()); return; }
    {
        char p[RW_PATH_MAX];
        fs_join(p, paths_data_dir(), "games");
        snprintf(out, cap, "%s", p);
    }
}

static void print_disc(const psp_disc *d)
{
    if (d->ver)
        printf("%s, %s (%s, recognised)\n", d->ver->name, d->build->name, d->ver->id);
    else if (d->same_id)
        printf("%s %s: an unknown build of %s (EBOOT.BIN %s)\n", d->disc_id, d->disc_version, d->same_id->name, d->eboot_sha1);
    else
        printf("%s %s \"%s\": not Final Fantasy IV: The Complete Collection\n", d->disc_id, d->disc_version, d->title);
}

typedef struct { size_t root_len; bool print; } scan_print;

static void scan_file(const char *path, bool is_elf, const rw_version *ver, const char *note, void *user)
{
    scan_print *p = user;
    (void)is_elf; (void)ver;
    if (p->print) printf("  %s: %s\n", path + p->root_len, note);
}

int launcher_scan(const char *games_dir, bool print)
{
    library lib;
    scan_print p = {strlen(games_dir) + 1, print};
    library_scan(&lib, games_dir, scan_file, &p);
    if (print && lib.n) {
        printf("\n");
        for (int i = 0; i < lib.n; i++) {
            const library_version *v = &lib.v[i];
            printf("%-18s %s\n", v->ver->name,
                   library_ready(v) ? "ready (dump and decrypted EBOOT.BIN)"
                   : v->dump[0] ? "decrypted EBOOT.BIN missing: decrypt PSP_GAME/SYSDIR/EBOOT.BIN and put it in the games folder"
                                : "dump missing (only the decrypted EBOOT.BIN was found)");
        }
    }
    return lib.dumps;
}

/* A file named on the command line: a path, or a file in the games folder. */
static bool find_file(const char *arg, char *path, size_t cap)
{
    snprintf(path, cap, "%s", arg);
    if (fs_is_file(path) || fs_is_dir(path)) return true;
    {
        char games[RW_PATH_MAX];
        launcher_games_dir(NULL, games, sizeof games);
        if (fs_join(path, games, arg) && (fs_is_file(path) || fs_is_dir(path))) return true;
    }
    fprintf(stderr, "no such file: %s\n", arg);
    return false;
}

static int identify_elf(const char *path)
{
    psp_elf_info info;
    char err[128], note[256];
    if (!psp_elf_identify(path, &info, err, sizeof err)) {
        printf("%s\n", err);
        return 1;
    }
    printf("format:        ELF (%s), %u bytes\n", info.type == PSP_ELF_PRX ? "PSP relocatable module" : "executable", (unsigned)info.size);
    printf("module:        %s (attributes %04x, version %04x)\n", info.module_name, info.mod_attr, info.mod_version);
    printf("entry:         0x%08x\n", (unsigned)info.entry);
    printf("SHA-1:         %s\n", info.sha1);
    library_identify_elf(path, note, sizeof note);
    printf("version:       %s\n", note);
    return 0;
}
/* A dump named on the command line (an ISO, a CHD or a disc folder): a path, or one in the games folder. */
static bool open_dump(const char *arg, psp_disc *d)
{
    char err[160], path[RW_PATH_MAX];
    snprintf(path, sizeof path, "%s", arg);
    if (!fs_is_file(path) && !fs_is_dir(path)) {
        char games[RW_PATH_MAX];
        launcher_games_dir(NULL, games, sizeof games);
        if (!fs_join(path, games, arg) || (!fs_is_file(path) && !fs_is_dir(path))) {
            fprintf(stderr, "no such file: %s\n", arg);
            return false;
        }
    }
    if (!psp_disc_open(d, path, err, sizeof err)) {
        fprintf(stderr, "%s: %s\n", arg, err);
        return false;
    }
    return true;
}

static int cmd_identify(const char *arg)
{
    psp_disc d;
    char path[RW_PATH_MAX];
    if (!find_file(arg, path, sizeof path)) return 1;
    if (psp_elf_sniff(path)) return identify_elf(path);
    if (!open_dump(arg, &d)) return 1;
    if (d.kind == DUMP_CHD) printf("format:        CHD (%s), image %llu bytes\n", d.chd_info, (unsigned long long)d.image->size);
    else if (d.kind == DUMP_FOLDER) printf("format:        disc folder, read as a %llu-byte ISO 9660 image\n", (unsigned long long)d.image->size);
    else printf("format:        ISO 9660\n");
    printf("UMD_DATA.BIN:  %s\n", d.umd_data[0] ? d.umd_data : "(none)");
    printf("DISC_ID:       %s\n", d.disc_id);
    printf("DISC_VERSION:  %s\n", d.disc_version);
    printf("TITLE:         %s\n", d.title);
    printf("EBOOT.BIN:     %u bytes, SHA-1 %s\n", (unsigned)d.eboot_size, d.eboot_sha1);
    printf("ELF inside:    %u bytes (the size of its decrypted EBOOT.BIN)\n", (unsigned)d.eboot_elf_size);
    printf("version:       ");
    print_disc(&d);
    psp_disc_close(&d);
    return 0;
}

static void verify_line(const char *path, const char *status, void *user)
{
    (void)user;
    if (strcmp(status, "ok") != 0) printf("  %-8s %s\n", status, path);
}

static int cmd_verify(const char *arg)
{
    psp_disc d;
    psp_verify_result r;
    bool good;
    char path[RW_PATH_MAX];
    if (!find_file(arg, path, sizeof path)) return 1;
    if (psp_elf_sniff(path)) {
        char note[256];
        const rw_version *ver = library_identify_elf(path, note, sizeof note);
        printf("%s\n%s\n", note, ver ? "VERIFIED" : "FAILED: not a known decrypted EBOOT.BIN");
        return ver ? 0 : 1;
    }
    if (!open_dump(arg, &d)) return 1;
    if (!d.ver) {
        print_disc(&d);
        printf("cannot verify: the version is not recognised\n");
        psp_disc_close(&d);
        return 1;
    }
    printf("%s: checking every file ...\n", d.ver->name);
    if (!psp_disc_verify(&d, verify_line, NULL, &r)) {
        printf("FAILED: the dump could not be read to the end\n");
        psp_disc_close(&d);
        return 1;
    }
    printf("%d files: %d ok, %d differ, %d missing, %d extra\n", r.files + r.missing, r.ok, r.differs, r.missing, r.extra);
    if (r.image_known)
        printf("whole image: %s (%s)\n", r.image_sha1,
               r.image_match ? "the same as the recorded dump" : "not the recorded dump; fine when every file is ok");
    good = r.differs == 0 && r.missing == 0;
    printf("%s\n", good ? "VERIFIED" : "FAILED: the dump is damaged or modified");
    psp_disc_close(&d);
    return good ? 0 : 1;
}

static void extract_line(const char *path, uint32_t size, void *user)
{
    (void)user;
    printf("  %s (%u bytes)\n", path, (unsigned)size);
}

static int cmd_extract(const char *arg, const char *out)
{
    psp_disc d;
    char dir[RW_PATH_MAX], base[RW_PATH_MAX], stamp[RW_PATH_MAX];
    config c;
    bool ok;
    if (!open_dump(arg, &d)) return 1;
    if (out) {
        snprintf(dir, sizeof dir, "%s", out);
        snprintf(base, sizeof base, "%s", out);
    } else {
        if (!d.ver) {
            fprintf(stderr, "not recognised: give an output folder (rw --cli extract <dump> <folder>)\n");
            psp_disc_close(&d);
            return 1;
        }
        fs_join(base, paths_built_dir(), d.ver->id);
        fs_join(dir, base, "disc");
    }
    /* The stamp goes last: a half-written folder is never taken for a finished one. */
    fs_join(stamp, base, "disc.ini");
    fs_remove(stamp);
    printf("extracting to %s\n", dir);
    ok = psp_disc_extract(&d, dir, extract_line, NULL);
    if (ok) {
        config_init(&c);
        config_set(&c, "version", d.ver ? d.ver->id : "unrecognised");
        config_set(&c, "disc_id", d.disc_id);
        config_set(&c, "disc_version", d.disc_version);
        config_set(&c, "eboot_sha1", d.eboot_sha1);
        ok = config_save(&c, stamp);
        config_free(&c);
    }
    printf("%s\n", ok ? "done" : "FAILED");
    psp_disc_close(&d);
    return ok ? 0 : 1;
}

static void manifest_line(const char *path, uint32_t size, uint32_t lba, const char *sha1_hex, void *user)
{
    (void)user;
    printf("    {\"%s\", %uu, \"%s\", 0x%06Xu},\n", path, (unsigned)size, sha1_hex, (unsigned)lba);
}

static int cmd_manifest(const char *arg)
{
    psp_disc d;
    bool ok;
    if (!open_dump(arg, &d)) return 1;
    printf("/* %s %s, EBOOT.BIN %s */\nstatic const rw_file_hash files_%s[] = {\n", d.disc_id, d.disc_version,
           d.eboot_sha1, d.disc_id);
    ok = psp_disc_manifest(&d, manifest_line, NULL);
    printf("};\n");
    psp_disc_close(&d);
    return ok ? 0 : 1;
}

/* rw --cli movie <dump> [name]: decodes the disc's movies (or the one whose path contains name) as fast
   as it can and prints the time per frame and a checksum of every picture, so a change to the decoder
   can be timed and shown to leave the pictures as they were. */
typedef struct { char paths[32][128]; int n; } movie_list;

static void movie_line(const char *path, uint32_t size, uint32_t lba, const char *sha1_hex, void *user)
{
    movie_list *l = user;
    size_t n = strlen(path);
    (void)size; (void)lba; (void)sha1_hex;
    if (n > 4 && fs_has_ext(path, ".pmf") && l->n < 32) snprintf(l->paths[l->n++], sizeof l->paths[0], "%s", path);
}

static int cmd_movie(const char *arg, const char *name)
{
    static movie_list l;
    psp_disc d;
    double all_dec = 0, all_rgb = 0;
    long all_frames = 0;
    if (!open_dump(arg, &d)) return 1;
    l.n = 0;
    psp_disc_manifest(&d, movie_line, &l);
    for (int i = 0; i < l.n; i++) {
        size_t n = 0;
        uint8_t *f;
        psmf_video v;
        h264_dec *dec;
        uint8_t *rgba = NULL;
        uint64_t hash = 1469598103934665603ull, t_dec = 0, t_rgb = 0;
        int frames = 0, w = 0, h = 0;
        if (name && !strstr(l.paths[i], name)) continue;
        f = iso_read_file(&d.fs, l.paths[i], 256u << 20, &n);
        if (!f || psmf_demux(f, n, &v) != 0) { printf("%-40s can't read it as PSMF\n", l.paths[i]); free(f); continue; }
        free(f);
        dec = h264_create();
        for (int a = 0; a < v.n_au; a++) {
            uint64_t t0 = rw_now_ns(), t1;
            int r = h264_decode(dec, v.es + v.au[a], v.au[a + 1] - v.au[a]);
            t1 = rw_now_ns();
            t_dec += t1 - t0;
            if (r < 0) { printf("%-40s access unit %d doesn't decode\n", l.paths[i], a); break; }
            if (r == 0 || !h264_picture_size(dec, &w, &h)) continue;
            if (!rgba) rgba = malloc((size_t)w * h * 4);
            if (!rgba) break;
            t0 = rw_now_ns();
            h264_to_rgba(dec, rgba, w * 4);
            t_rgb += rw_now_ns() - t0;
            for (size_t k = 0; k < (size_t)w * h * 4; k++) hash = (hash ^ rgba[k]) * 1099511628211ull;
            frames += r;
        }
        printf("%-40s %dx%d %5d frames  decode %6.2f ms/frame  rgba %5.2f ms/frame  %016llx\n", l.paths[i], w, h,
               frames, frames ? t_dec / 1e6 / frames : 0.0, frames ? t_rgb / 1e6 / frames : 0.0, (unsigned long long)hash);
        all_dec += t_dec / 1e6;
        all_rgb += t_rgb / 1e6;
        all_frames += frames;
        free(rgba);
        h264_destroy(dec);
        psmf_free(&v);
    }
    if (all_frames)
        printf("all: %ld frames, decode %.2f ms/frame, rgba %.2f ms/frame\n", all_frames, all_dec / all_frames, all_rgb / all_frames);
    psp_disc_close(&d);
    return 0;
}

/* What boot runs: a title ID ("ULES01521") found in the games folder, or a decrypted EBOOT.BIN
   (its dump is looked up in the games folder by version). */
static bool find_game(const char *arg, char *elf, char *dump, size_t cap)
{
    static library lib;
    char games[RW_PATH_MAX], note[256];
    const rw_version *ver = NULL;
    const library_version *v;
    launcher_games_dir(NULL, games, sizeof games);
    dump[0] = 0;
    if (fs_is_file(arg)) {
        snprintf(elf, cap, "%s", arg);
        ver = library_identify_elf(arg, note, sizeof note);
    } else {
        ver = versions_by_id(arg);
        if (!ver) { fprintf(stderr, "%s: not a file nor a title ID (such as ULUS10560)\n", arg); return false; }
        elf[0] = 0;
    }
    if (ver) {
        library_scan(&lib, games, NULL, NULL);
        v = library_find(&lib, ver);
        if (v && v->dump[0]) snprintf(dump, cap, "%s", v->dump);
        if (!elf[0] && v && v->elf[0]) snprintf(elf, cap, "%s", v->elf);
    }
    if (!elf[0]) { fprintf(stderr, "%s: no decrypted EBOOT.BIN of this version in %s\n", arg, games); return false; }
    if (!dump[0]) fprintf(stderr, "warning: no dump of this version in %s; the game will find no files\n", games);
    return true;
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

/* The displayed frame: at 960x544 with --game-font (its sharp text), else 480x272. */
static bool save_frame(psp *p, const char *path)
{
    static uint8_t rgba[960 * 544 * 4];
    if (!psp_game_font_on(p)) return psp_frame_rgba(p, rgba) && png_write_rgba(path, rgba, 480, 272);
    return psp_frame_rgba_hd(p, rgba) && png_write_rgba(path, rgba, 960, 544);
}

/* boot's per-vblank hook: screenshots (--shots every, --shot-from first) to <data>/shots/vNNNNNN.png,
   and scripted pad input (--input "from-to:MASK,..." in vblanks, PSP_CTRL_* bits in hex). */
#define MAX_PRESSES 512
#define MAX_WALKS 64     /* --walk options: a long route is many walks, one per map */
typedef struct { uint64_t t; int nleg; bool started; char dir[64]; int to[64]; } walk_plan;   /* --walk */
/* a game state: every word at addr, masked by mask, non-zero (zero when the condition is negated) */
typedef struct { int n; uint32_t addr[4], mask[4]; bool zero[4]; } state_test;

typedef struct {
    uint32_t every, from, trace_from;
    uint32_t watch;               /* --watch: 16 bytes printed at each screenshot (the game's variables) */
    bool dump_ram;                /* --dump-ram: the guest RAM saved next to each screenshot */
    char dir[RW_PATH_MAX];
    int npress;
    struct { uint64_t a, b; uint32_t mask, period, held; } press[MAX_PRESSES];   /* pulses, see parse_input */
    /* --free a[&m][,!b[&m]...]@v[-w]: from vblank v the input timeline only runs while the game gives the
       player control (the word at each a, masked by m, non-zero; at each !b zero); in between,
       --busy-input pulses play (battles, scenes, dialogs), so a scripted walk survives random battles
       whatever their length. From clock w on the timeline runs every vblank again (menus, which the
       conditions take for a scene) */
    state_test free;
    uint32_t busy_period, busy_mask[8];
    int nbusy;
    uint64_t free_from, free_until, clock, busy_count;
    /* --idle a[&m][,!b[&m]...] (up to 4 of them): while one holds the busy pulses press nothing (a map
       change, where a press reaches the next map early; a boss that counters every attack in one
       form: wait it out) */
    state_test idle[4];
    int nidle;
    /* --hold a[&m][,!b[&m]...]:MASK/N[@t]: from clock t, MASK held, on top of the pulses, for the first N
       vblanks of each time the state holds (L and R in a battle: the party runs from random battles,
       which Attack alone can't always win; a battle that can't be fled is fought after N, since holding
       them stalls it) */
    state_test hold;
    uint32_t hold_mask, hold_for, hold_n;
    uint64_t hold_from;
    /* --settle n: no busy pulses for n vblanks after the player's tile jumps (a map change): a press
       while the next map fades in starts an examine there (Kaipo's gate: "Monster-in-a-box!") */
    uint32_t settle;
    uint64_t settle_until;
    int settle_x, settle_y;
    /* --walk t:LEGS: at clock t the timeline waits while the player walks LEGS ("U137" holds up until
       the tile's y is 137), steered by what the game shows (--walker: the tile, x and y as u16, and a
       byte that is non-zero while a step is under way), so the walk can't drift whatever interrupts it */
    uint32_t walker, walk_step, walk_hold;
    int nwalk, cur_walk, cur_leg, still;
    int last_x, last_y;
    int wait_left;   /* a W leg under way: vblanks left, -1 when none */
    walk_plan walk[MAX_WALKS];
} boot_hook;

static uint32_t guest_u16(const psp *p, uint32_t a)
{
    uint32_t o = a - PSP_RAM_BASE;
    return o <= PSP_RAM_SIZE - 2 ? (uint32_t)p->ram[o] | (uint32_t)p->ram[o + 1] << 8 : 0;
}

static uint32_t guest_u32(const psp *p, uint32_t a)
{
    return guest_u16(p, a) | guest_u16(p, a + 2) << 16;
}

/* The buttons of the walk under way (none when it's done, which moves on to the next leg or walk). */
static uint32_t walk_buttons(boot_hook *h, const psp *p)
{
    int x = (int)guest_u16(p, h->walker), y = (int)guest_u16(p, h->walker + 2);
    bool stepping = (guest_u16(p, h->walk_step & ~1u) >> (h->walk_step & 1) * 8 & 0xFF) != 0;
    bool jumped = h->last_x >= 0 && (abs(x - h->last_x) > 1 || abs(y - h->last_y) > 1);
    h->still = x != h->last_x || y != h->last_y || stepping ? 0 : h->still + 1;
    h->last_x = x;
    h->last_y = y;
    while (h->cur_walk < h->nwalk) {
        walk_plan *w = &h->walk[h->cur_walk];
        if (h->clock < w->t) return 0;   /* the next walk waits for its clock */
        if (!w->started) {
            /* the tile last seen is from before this walk (a scene may have moved the player since):
               not a map change */
            w->started = true;
            jumped = false;
            h->still = 0;
        }
        if (h->cur_leg >= w->nleg) {
            h->cur_walk++;
            h->cur_leg = 0;
            continue;
        }
        char d = w->dir[h->cur_leg];
        /* "W70": 70 vblanks of control with nothing pressed (after a scene or a ladder the game ignores the
           pad for a while, which a leg would take for a wall) */
        if (d == 'W') {
            if (h->wait_left < 0) h->wait_left = w->to[h->cur_leg];
            if (h->wait_left <= 0) {
                h->wait_left = -1;
                h->cur_leg++;
                h->still = 0;
                jumped = false;
                continue;
            }
            h->wait_left--;
            return 0;
        }
        /* a lowercase leg is exact: a step too far (a battle that starts as a step ends can add one)
           is walked back */
        bool exact = d >= 'a';
        if (exact) d = (char)(d - 'a' + 'A');
        int pos = d == 'U' || d == 'D' ? y : x, sign = d == 'U' || d == 'L' ? -1 : 1;
        int left = (w->to[h->cur_leg] - pos) * sign;   /* steps still to take */
        /* a leg ends on its tile, on a map change, or against a wall (no step for a second) */
        if (((exact ? left == 0 : left <= 0) && !stepping) || jumped || h->still > 60) {
            h->cur_leg++;
            h->still = 0;
            jumped = false;
            continue;
        }
        /* the step under way lands on the target: let go, or the game starts one more */
        if (exact && left < 0) {   /* back the other way */
            if (left == -1 && stepping) return h->walk_hold;
            d = d == 'U' ? 'D' : d == 'D' ? 'U' : d == 'L' ? 'R' : 'L';
        } else if (left <= 0 || (left == 1 && stepping)) {
            return h->walk_hold;
        }
        return h->walk_hold | (d == 'U' ? 0x10u : d == 'R' ? 0x20u : d == 'D' ? 0x40u : 0x80u);
    }
    return 0;
}

static bool parse_input(boot_hook *h, const char *s)
{
    while (*s) {
        unsigned long long a, b;
        unsigned mask;
        int used = 0;
        unsigned period = 0, held = 0;
        if (sscanf(s, "%llu-%llu:%x%n", &a, &b, &mask, &used) != 3 || h->npress >= MAX_PRESSES) return false;
        s += used;
        /* "a-b:MASK/P[/H]": pressed for the first H (half) of every P vblanks from a to b (mashing a button) */
        if (*s == '/') {
            used = 0;
            if (sscanf(s + 1, "%u%n", &period, &used) != 1 || period < 2) return false;
            s += 1 + used;
            held = period / 2;
            if (*s == '/') {
                used = 0;
                if (sscanf(s + 1, "%u%n", &held, &used) != 1 || held == 0 || held >= period) return false;
                s += 1 + used;
            }
        }
        h->press[h->npress].a = a;
        h->press[h->npress].b = b;
        h->press[h->npress].mask = mask;
        h->press[h->npress].period = period;
        h->press[h->npress].held = held;
        h->npress++;
        if (*s == ',') s++;
        else if (*s) return false;
    }
    return true;
}

static bool state_holds(const psp *p, const state_test *t)
{
    for (int i = 0; i < t->n; i++)
        if (((guest_u32(p, t->addr[i]) & t->mask[i]) == 0) != t->zero[i]) return false;
    return t->n > 0;
}

/* "a[&m][,!b[&m]...]": hex addresses and masks; returns where the list ends, NULL when it's malformed */
static const char *parse_state(const char *q, state_test *t)
{
    t->n = 0;
    for (;;) {
        bool zero = *q == '!';
        unsigned a, m = 0xFFFFFFFFu;
        int used = 0;
        if (t->n >= 4 || sscanf(q + zero, "%x%n", &a, &used) != 1) return NULL;
        q += zero + used;
        if (*q == '&') {
            if (sscanf(q + 1, "%x%n", &m, &used) != 1) return NULL;
            q += 1 + used;
        }
        t->addr[t->n] = a;
        t->mask[t->n] = m;
        t->zero[t->n++] = zero;
        if (*q != ',') return q;
        q++;
    }
}

static void boot_vblank(psp *p, void *user)
{
    boot_hook *h = user;
    uint32_t buttons = 0;
    bool busy = false;
    if (!h->free.n || p->vblanks < h->free_from) {
        h->clock = p->vblanks;   /* the timeline is the vblank count until --free takes over */
    } else if (!h->free_until || h->clock < h->free_until) {
        busy = !state_holds(p, &h->free);
    }
    if (h->settle && h->walker) {
        int x = (int)guest_u16(p, h->walker), y = (int)guest_u16(p, h->walker + 2);
        if (h->settle_x >= 0 && (abs(x - h->settle_x) > 1 || abs(y - h->settle_y) > 1))
            h->settle_until = p->vblanks + h->settle;
        h->settle_x = x;
        h->settle_y = y;
    }
    if (!busy) h->hold_n = 0;
    if (busy) {
        bool idle = p->vblanks < h->settle_until;
        for (int i = 0; i < h->nidle && !idle; i++) idle = state_holds(p, &h->idle[i]);
        if (h->nbusy && !idle && h->busy_count % h->busy_period < h->busy_period / 2)   /* the k-th pulse: mask k */
            buttons = h->busy_mask[h->busy_count / h->busy_period % (uint64_t)h->nbusy];
        if (h->hold_mask && h->clock >= h->hold_from && state_holds(p, &h->hold)) {
            if (h->hold_n < h->hold_for) buttons |= h->hold_mask;
            h->hold_n++;
        } else {
            h->hold_n = 0;
        }
        h->busy_count++;
    } else {
        bool walking = h->cur_walk < h->nwalk && h->clock >= h->walk[h->cur_walk].t;
        if (walking) {
            buttons = walk_buttons(h, p);
            walking = h->cur_walk < h->nwalk && h->clock >= h->walk[h->cur_walk].t;
        }
        if (!walking) {   /* the timeline waits for the walk */
            uint64_t t = h->clock++;
            for (int i = 0; i < h->npress; i++)
                if (t >= h->press[i].a && t <= h->press[i].b
                    && (!h->press[i].period || (t - h->press[i].a) % h->press[i].period < h->press[i].held))
                    buttons |= h->press[i].mask;
        }
    }
    p->buttons = buttons;
    if (h->trace_from && p->vblanks == h->trace_from) { p->trace_hle = true; log_set_level(LOG_DEBUG); }
    if (h->every && p->vblanks >= h->from && (p->vblanks - h->from) % h->every == 0) {
        char name[32], path[RW_PATH_MAX];
        snprintf(name, sizeof name, "v%06llu.png", (unsigned long long)p->vblanks);
        fs_join(path, h->dir, name);
        save_frame(p, path);
        if (h->dump_ram) {
            snprintf(name, sizeof name, "v%06llu.ram", (unsigned long long)p->vblanks);
            fs_join(path, h->dir, name);
            FILE *f = fopen(path, "wb");
            if (f) {
                fwrite(p->ram, 1, PSP_RAM_SIZE, f);
                fclose(f);
            }
        }
        if (h->watch - PSP_RAM_BASE < PSP_RAM_SIZE - 16) {
            const uint8_t *m = p->ram + (h->watch - PSP_RAM_BASE);
            printf("watch v%06llu %08X:", (unsigned long long)p->vblanks, h->watch);
            for (int i = 0; i < 16; i++) printf(" %02X", m[i]);
            /* the input timeline's clock (it only runs while the player has control under --free):
               where a scripted walk after a scene has to start */
            if (h->free.n) printf(" clock %llu leg %d.%d buttons %04X", (unsigned long long)h->clock, h->cur_walk, h->cur_leg,
                                  (unsigned)p->buttons);
            printf("\n");
        }
    }
}

/* --wav: the game's sound as a 16-bit stereo WAV, and a summary (seconds with sound, the peak) for
   the deep test's "sound not silent" check. */
typedef struct {
    FILE *f;
    uint32_t rate, bytes;
    uint64_t frames, loud_frames;   /* loud: a frame above -60 dB on either side */
    int peak;
} wav_rec;

static void wav_header(wav_rec *w)
{
    uint8_t h[44] = {'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'A', 'V', 'E', 'f', 'm', 't', ' ', 16, 0, 0, 0, 1, 0, 2, 0};
    uint32_t v = 36 + w->bytes;
    memcpy(h + 4, &v, 4);
    memcpy(h + 24, &w->rate, 4);
    v = w->rate * 4;
    memcpy(h + 28, &v, 4);
    h[32] = 4;
    h[34] = 16;
    memcpy(h + 36, "data", 4);
    memcpy(h + 40, &w->bytes, 4);
    fseek(w->f, 0, SEEK_SET);
    fwrite(h, 1, sizeof h, w->f);
    fseek(w->f, 0, SEEK_END);
}

static void wav_out(const int16_t *stereo, uint32_t frames, uint32_t rate, void *user)
{
    wav_rec *w = user;
    w->rate = rate;
    for (uint32_t i = 0; i < frames; i++) {
        int l = abs(stereo[2 * i]), r = abs(stereo[2 * i + 1]), m = l > r ? l : r;
        if (m > w->peak) w->peak = m;
        if (m > 32) w->loud_frames++;
    }
    w->frames += frames;
    if (w->f) {
        fwrite(stereo, 4, frames, w->f);
        w->bytes += frames * 4;
    }
}

static int cmd_boot(int argc, char **argv)
{
    static wav_rec wav;
    const char *wav_path = NULL;
    bool skip_movies = false, use_game_font = false;
    static boot_hook hook;
    uint64_t vblanks = 0, draw_from = 0;
    char elf_path[RW_PATH_MAX], dump[RW_PATH_MAX], err[200], note[256], ms[RW_PATH_MAX], shot[RW_PATH_MAX];
    uint64_t steps = 2000000000ull;
    bool trace = false, interp = false;
    size_t n = 0;
    uint8_t *elf;
    psp *p;
    const rw_version *ver;
    psp_run why;
    char rdir[RW_PATH_MAX], rid[64];
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--trace-hle") == 0) trace = true;
        else if (strcmp(argv[i], "--dump-ram") == 0) hook.dump_ram = true;
        else if (strcmp(argv[i], "--free") == 0 && i + 1 < argc) {
            const char *q = parse_state(argv[++i], &hook.free);
            unsigned long long from = 0, until = 0;
            int used = 0;
            bool ok = q && sscanf(q, "@%llu%n", &from, &used) == 1;
            if (ok && q[used] == '-') ok = sscanf(q + used + 1, "%llu", &until) == 1 && until > 0;
            hook.free_from = from;
            hook.free_until = until;
            if (!ok) {
                fprintf(stderr, "--free: expected a[&m][,!b[&m]...]@vblank[-clock] (hex addresses and masks, decimal vblank and clock)\n");
                return 2;
            }
        }
        else if (strcmp(argv[i], "--idle") == 0 && i + 1 < argc) {
            const char *q = hook.nidle < 4 ? parse_state(argv[++i], &hook.idle[hook.nidle]) : NULL;
            if (!q || *q) { fprintf(stderr, "--idle: expected a[&m][,!b[&m]...] (hex), at most 4 times\n"); return 2; }
            hook.nidle++;
        }
        else if (strcmp(argv[i], "--hold") == 0 && i + 1 < argc) {
            const char *q = parse_state(argv[++i], &hook.hold);
            unsigned mask = 0, frames = 0;
            unsigned long long from = 0;
            int used = 0;
            if (!q || *q != ':' || sscanf(q + 1, "%x/%u%n", &mask, &frames, &used) != 2 || !mask || !frames
                || (q[1 + used] && sscanf(q + 1 + used, "@%llu", &from) != 1)) {
                fprintf(stderr, "--hold: expected a[&m][,!b[&m]...]:MASK/N[@t] (hex, then vblanks and a clock)\n");
                return 2;
            }
            hook.hold_from = from;
            hook.hold_mask = mask;
            hook.hold_for = frames;
        }
        else if (strcmp(argv[i], "--settle") == 0 && i + 1 < argc) {
            hook.settle = (uint32_t)strtoul(argv[++i], NULL, 0);
            hook.settle_x = -1;
        }
        else if (strcmp(argv[i], "--walker") == 0 && i + 1 < argc) {
            unsigned a, b, m = 0;
            if (sscanf(argv[++i], "%x,%x/%x", &a, &b, &m) < 2) { fprintf(stderr, "--walker: expected TILE,STEP[/MASK] (hex)\n"); return 2; }
            hook.walker = a;
            hook.walk_step = b;
            hook.walk_hold = m;
        }
        else if (strcmp(argv[i], "--walk") == 0 && i + 1 < argc) {
            /* "t:U137,R106,...": legs of a walk starting at clock t */
            const char *q = argv[++i];
            unsigned long long t = 0;
            int used = 0;
            walk_plan *w = &hook.walk[hook.nwalk < MAX_WALKS ? hook.nwalk : MAX_WALKS - 1];
            bool ok = hook.nwalk < MAX_WALKS && sscanf(q, "%llu:%n", &t, &used) == 1 && used > 0;
            w->t = t;
            w->nleg = 0;
            q += used;
            while (ok && *q) {
                int to;
                if (w->nleg >= 64 || !*q || !strchr("UDLRudlrW", *q) || sscanf(q + 1, "%d%n", &to, &used) != 1) { ok = false; break; }
                w->dir[w->nleg] = *q;
                w->to[w->nleg++] = to;
                q += 1 + used;
                if (*q == ',') q++;
            }
            if (!ok || !w->nleg) { fprintf(stderr, "--walk: expected t:U137,R106,... (clock, then a direction and a tile per leg)\n"); return 2; }
            hook.nwalk++;
            hook.last_x = -1;
            hook.wait_left = -1;
        }
        else if (strcmp(argv[i], "--busy-input") == 0 && i + 1 < argc) {
            /* "MASK[+MASK...]/P": one pulse every P vblanks, each pulse the next mask in turn */
            const char *q = argv[++i];
            int used = 0;
            hook.nbusy = 0;
            while (hook.nbusy < 8 && sscanf(q, "%x%n", &hook.busy_mask[hook.nbusy], &used) == 1) {
                hook.nbusy++;
                q += used;
                if (*q != '+') break;
                q++;
            }
            if (!hook.nbusy || sscanf(q, "/%u", &hook.busy_period) != 1 || hook.busy_period < 2) {
                fprintf(stderr, "--busy-input: expected MASK[+MASK...]/P (hex buttons, vblanks)\n");
                return 2;
            }
        }
        else if (strcmp(argv[i], "--wav") == 0 && i + 1 < argc) wav_path = argv[++i];
        else if (strcmp(argv[i], "--skip-movies") == 0) skip_movies = true;
        else if (strcmp(argv[i], "--game-font") == 0) use_game_font = true;
        else if (strcmp(argv[i], "--watch") == 0 && i + 1 < argc) hook.watch = (uint32_t)strtoul(argv[++i], NULL, 16);
        else if (strcmp(argv[i], "--interp") == 0) interp = true;
        else if (strcmp(argv[i], "--recomp-dir") == 0 && i + 1 < argc) recomp_set_base(argv[++i]);
        else if (strcmp(argv[i], "--shots") == 0 && i + 1 < argc) hook.every = (uint32_t)strtoul(argv[++i], NULL, 0);
        else if (strcmp(argv[i], "--trace-from") == 0 && i + 1 < argc) hook.trace_from = (uint32_t)strtoul(argv[++i], NULL, 0);
        else if (strcmp(argv[i], "--shot-from") == 0 && i + 1 < argc) hook.from = (uint32_t)strtoul(argv[++i], NULL, 0);
        else if (strcmp(argv[i], "--vblanks") == 0 && i + 1 < argc) vblanks = strtoull(argv[++i], NULL, 0);
        else if (strcmp(argv[i], "--draw-from") == 0 && i + 1 < argc) draw_from = strtoull(argv[++i], NULL, 0);
        else if (strcmp(argv[i], "--input") == 0 && i + 1 < argc) {
            if (!parse_input(&hook, argv[++i])) { fprintf(stderr, "--input: expected from-to:MASK,... (vblanks, hex buttons)\n"); return 2; }
        }
        else steps = strtoull(argv[i], NULL, 0);
    }
    if (!find_game(argv[1], elf_path, dump, sizeof elf_path)) return 1;
    ver = library_identify_elf(elf_path, note, sizeof note);
    printf("game:    %s\n", note);
    elf = read_all(elf_path, &n);
    if (!elf) { fprintf(stderr, "can't read %s\n", elf_path); return 1; }
    fs_join(ms, paths_data_dir(), "memstick");
    fs_mkdirs(ms);
    p = psp_create();
    if (!p) { free(elf); fprintf(stderr, "out of memory\n"); return 1; }
    p->trace_hle = trace;
    p->draw_from = draw_from;
    {
        const char *slow = getenv("RW_SLOW_MS");   /* log vblanks that took the host longer (psp.c, slow_vblank) */
        if (slow) {
            uint64_t slow_ms = strtoull(slow, NULL, 0);   /* 0: one vblank, as in the game window */
            p->slow_ns = slow_ms ? slow_ms * 1000000u : PSP_VBLANK_NS;
        }
    }
    if (ver) psp_set_region(p, ver->id);
    if (trace) log_set_level(LOG_DEBUG);   /* the system calls and what they did (file names...) */
    if (!psp_load(p, elf, n, dump, ms, err, sizeof err)) {
        fprintf(stderr, "can't load %s: %s\n", elf_path, err);
        free(elf);
        psp_destroy(p);
        return 1;
    }
    free(elf);
    printf("module:  %s at 0x%08X-0x%08X, module_start 0x%08X; disc %s\n", p->mod.name, p->mod.base, p->mod.end,
           p->mod.module_start, dump[0] ? dump : "none");
    if (!interp && recomp_paths(p, rdir, sizeof rdir, rid, sizeof rid)) {
        if (recomp_load(p, rdir, err, sizeof err)) printf("native:  %s\n", rdir);
        else printf("native:  none, interpreter only (%s)\n", err);
    }
    if (hook.every) {
        fs_join(hook.dir, paths_data_dir(), "shots");
        fs_mkdirs(hook.dir);
    }
    p->on_vblank = boot_vblank;
    p->on_vblank_user = &hook;
    p->skip_movies = skip_movies;
    psp_set_game_font(p, use_game_font ? game_font() : NULL);
    if (wav_path) {
        memset(&wav, 0, sizeof wav);
        wav.rate = PSP_AUDIO_RATE;
        if (!(wav.f = fopen(wav_path, "wb"))) fprintf(stderr, "can't write %s\n", wav_path);
        else wav_header(&wav);
        p->audio_out = wav_out;
        p->audio_user = &wav;
    }
    if (vblanks) {
        p->vblank_limit = vblanks;
        if (steps == 2000000000ull) steps = UINT64_MAX / 2;   /* the vblank budget ends the run */
    }
    why = psp_run_steps(p, steps);
    psp_report(p, why, stdout);
    if (p->cpu->native) {
        const alg_cpu *c = p->cpu;
        uint64_t nat = c->native_steps - c->single_steps;
        printf("code:    %.2f%% of %llu instructions ran as recompiled code (%llu native, %llu handed to the interpreter)\n",
               c->steps ? 100.0 * (double)nat / (double)c->steps : 0.0, (unsigned long long)c->steps,
               (unsigned long long)nat, (unsigned long long)c->single_steps);
        printf("hints:   %d new entry points for the next recompile\n", recomp_save_hints(rdir));
    }
    if (wav_path) {
        if (wav.f) {
            wav_header(&wav);
            fclose(wav.f);
            wav.f = NULL;
        }
        printf("sound:   %.1f s, %.1f s of it not silent, peak %d\n", (double)wav.frames / wav.rate,
               (double)wav.loud_frames / wav.rate, wav.peak);
    }
    fs_join(shot, paths_data_dir(), "boot.png");
    if (save_frame(p, shot)) printf("\nscreenshot: %s (framebuffer 0x%08X, width %u, format %u)\n", shot, p->fb_addr, p->fb_width, p->fb_format);
    else printf("\nno screenshot: the game hasn't set a framebuffer\n");
    psp_destroy(p);
    return why == PSP_RUN_EXITED || why == PSP_RUN_LIMIT ? 0 : 3;
}

static int cmd_recompile(int argc, char **argv)
{
    const char *arg = argv[1];
    char elf_path[RW_PATH_MAX], dump[RW_PATH_MAX], err[400], dir[RW_PATH_MAX], id[64];
    size_t n = 0;
    uint8_t *elf;
    psp *p;
    cg_stats st;
    bool ok;
    for (int i = 2; i + 1 < argc; i++)
        if (strcmp(argv[i], "--recomp-dir") == 0) recomp_set_base(argv[++i]);
    if (!find_game(arg, elf_path, dump, sizeof elf_path)) return 1;
    elf = read_all(elf_path, &n);
    p = elf ? psp_create() : NULL;
    if (!p || !psp_load(p, elf, n, NULL, NULL, err, sizeof err)) { fprintf(stderr, "can't load %s\n", elf_path); free(elf); psp_destroy(p); return 1; }
    free(elf);
    if (!recomp_paths(p, dir, sizeof dir, id, sizeof id)) { fprintf(stderr, "path too long\n"); psp_destroy(p); return 1; }
    printf("recompiling %s (%s) into %s\n", p->mod.name, id, dir);
    ok = recomp_build(p, dir, &st, err, sizeof err);
    psp_destroy(p);
    if (!ok) { fprintf(stderr, "recompile failed: %s\n", err); return 1; }
    printf("%d functions (%llu found through pointers), %llu instructions, %.2f%% as C, %llu entry points, %d files\n",
           st.functions, (unsigned long long)st.pointer_entries, (unsigned long long)st.instructions,
           st.instructions ? 100.0 * (double)st.native / (double)st.instructions : 0.0, (unsigned long long)st.entries, st.files);
    return 0;
}

static int cmd_disasm(int argc, char **argv)
{
    char elf_path[RW_PATH_MAX], dump[RW_PATH_MAX], err[200];
    uint32_t addr = (uint32_t)strtoul(argv[2], NULL, 16), count = argc > 3 ? (uint32_t)strtoul(argv[3], NULL, 0) : 32;
    size_t n = 0;
    uint8_t *elf;
    psp *p;
    if (!find_game(argv[1], elf_path, dump, sizeof elf_path)) return 1;
    elf = read_all(elf_path, &n);
    p = elf ? psp_create() : NULL;
    if (!p || !psp_load(p, elf, n, NULL, NULL, err, sizeof err)) { fprintf(stderr, "can't load %s\n", elf_path); free(elf); psp_destroy(p); return 1; }
    free(elf);
    if (addr < p->mod.base) addr += p->mod.base;   /* an offset in the module (+xxxxxx) */
    for (uint32_t i = 0; i < count; i++, addr += 4) {
        char text[96];
        uint32_t w = alg_rd32(p->cpu, addr);
        const char *name = NULL;
        if (p->cpu->stop) break;
        alg_disasm(w, addr, text, sizeof text);
        /* calls to import stubs: name the function */
        if ((w >> 26) == 3) {
            uint32_t t = (addr & 0xF0000000u) | (w & 0x03FFFFFFu) << 2;
            for (int k = 0; k < p->mod.nimports; k++) if (p->mod.imports[k].stub == t) name = p->hle_name[k];
        }
        printf("%08X (+%06X)  %08X  %s%s%s\n", addr, addr - p->mod.base, w, text, name ? "    ; " : "", name ? name : "");
    }
    psp_destroy(p);
    return 0;
}

/* ---- the provider's versions: list, prepare, play (launcher_project.c) ---------------------- */

static int scan_versions(const char *folder, lv_entry *out, int cap)
{
    const launcher_provider *p = launcher_provider_active();
    char dir[RW_PATH_MAX];
    launcher_games_dir(folder, dir, sizeof dir);
    return p->scan ? p->scan(p->user, dir, NULL, NULL, out, cap) : 0;
}

static int list_versions(const char *folder)
{
    static lv_entry e[LV_MAX_ENTRIES];
    int n = scan_versions(folder, e, LV_MAX_ENTRIES);
    for (int i = 0; i < n; i++)
        printf("%-24s %s %s (%s, %s): %s%s%s%s\n", e[i].id, e[i].name, e[i].version, e[i].format, e[i].region,
               lnc_entry_state_label(&e[i], e[i].state), e[i].untested ? ", untested" : "", e[i].problem[0] ? " - " : "", e[i].problem);
    if (!n) printf("no supported versions\n");
    return 0;
}

typedef struct { const char *status; } prep_ctx;

/* The launcher reads this file while it waits: "<0..1><TAB><what>". Also printed for a person. */
static void prep_progress(void *ctx, float done, const char *what)
{
    prep_ctx *c = ctx;
    printf("  %3d%%  %s\n", (int)(done * 100 + 0.5f), what ? what : "");
    fflush(stdout);
    if (c->status) {
        FILE *f = fs_open(c->status, "wb");
        if (f) {
            fprintf(f, "%.3f\t%s\n", (double)done, what ? what : "");
            fclose(f);
        }
    }
}

/* prepare [id] [--status <file>]: recompiles a version, or with no id every version found and not
   recompiled yet (RecompLauncher's prepare). Exit codes: 0 done, 1 failed, 3 nothing to prepare. */
static int prepare_versions(int argc, char **argv)
{
    static lv_entry e[LV_MAX_ENTRIES];
    const launcher_provider *p = launcher_provider_active();
    const char *id = NULL;
    prep_ctx ctx = {NULL};
    int n, done = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--status") == 0 && i + 1 < argc) ctx.status = argv[++i];
        else if (argv[i][0] != '-') id = argv[i];
    }
    n = scan_versions(NULL, e, LV_MAX_ENTRIES);
    for (int i = 0; i < n; i++) {
        char err[256] = "";
        bool want = id ? strcmp(e[i].id, id) == 0 : e[i].state == LV_NOT_RECOMPILED;
        if (!want) continue;
        if (e[i].state == LV_NOT_FOUND || e[i].state == LV_CANT_RECOMPILE) {
            fprintf(stderr, "%s: %s\n", e[i].id, e[i].problem[0] ? e[i].problem : lnc_state_label(e[i].state));
            return 3;
        }
        printf("%s %s (%s %s)\n", e[i].addon ? "importing" : "recompiling", e[i].id, e[i].name, e[i].version);
        if (!p->prepare || !p->prepare(p->user, &e[i], prep_progress, &ctx, err, sizeof err)) {
            fprintf(stderr, "%s: %s\n", e[i].id, err[0] ? err : "failed");
            LOGE(SUB_LAUNCHER, "prepare %s: %s", e[i].id, err[0] ? err : "failed");
            return 1;
        }
        done++;
    }
    if (!done) {
        if (id) fprintf(stderr, "no version \"%s\"\n", id);
        else fprintf(stderr, "nothing to recompile\n");
        return 3;
    }
    return 0;
}

static void play_progress(void *ctx, float done, const char *what)
{
    (void)ctx;
    LOGI(SUB_LAUNCHER, "play: %3.0f%% %s", 100.0 * (double)done, what ? what : "");
}

int launcher_play(const char *id)
{
    static lv_entry e[LV_MAX_ENTRIES];
    const launcher_provider *p = launcher_provider_active();
    int n = scan_versions(NULL, e, LV_MAX_ENTRIES), best = -1;
    for (int i = 0; i < n; i++) {
        if (id ? strcmp(e[i].id, id) != 0 : e[i].state != LV_READY) continue;
        if (best < 0 || e[i].order > e[best].order) best = i;
    }
    if (best < 0)   /* an update can ask for a new recompile, and RecompLauncher only ever starts --play */
        for (int i = 0; i < n; i++)
            if (!id && e[i].state == LV_NOT_RECOMPILED && (best < 0 || e[i].order > e[best].order)) best = i;
    if (best >= 0 && e[best].state == LV_NOT_RECOMPILED && p->prepare) {
        char want[sizeof e[0].id], err[256] = "";
        snprintf(want, sizeof want, "%s", e[best].id);
        LOGI(SUB_LAUNCHER, "play: recompiling %s first", want);
        if (!p->prepare(p->user, &e[best], play_progress, NULL, err, sizeof err)) LOGE(SUB_LAUNCHER, "play: recompiling failed: %s", err);
        n = scan_versions(NULL, e, LV_MAX_ENTRIES);
        best = -1;
        for (int i = 0; i < n; i++)
            if (strcmp(e[i].id, want) == 0) best = i;
    }
    if (best < 0 || e[best].state != LV_READY) {
        LOGE(SUB_LAUNCHER, "play: %s", best < 0 ? "no such version is recompiled" : "that version isn't recompiled yet");
        return 3;
    }
    return p->play ? p->play(p->user, &e[best]) : 1;
}

static void help(void)
{
    printf("rw --cli <command>\n\n"
           "  help                 this list\n"
           "  version              the program's version\n"
           "  info                 the version and the folders it uses (data, logs, games)\n"
           "  scan [folder]        dumps and decrypted EBOOT.BINs in the games folder (or that\n"
           "                       folder), recognised and paired per version\n"
           "  identify <file>      a dump (ISO, CHD or a folder of the disc's files) or a\n"
           "                       decrypted EBOOT.BIN: IDs, hashes, version\n"
           "  verify <file>        a dump: every file against its recorded hashes;\n"
           "                       a decrypted EBOOT.BIN: its hash\n"
           "  extract <dump> [dir] every file, to <data>/<version>/disc or to dir\n"
           "  manifest <dump>      every file's size, SHA-1 and first sector, as C (for\n"
           "                       games/versions_files.inc)\n"
           "  boot <ver|elf> [n] [--vblanks v] [--shots v] [--shot-from v] [--input a-b:MASK,...]\n"
           "       [--trace-hle] [--trace-from v] [--interp] [--draw-from v] [--watch a] [--wav f]\n"
           "       [--skip-movies] [--game-font]\n"
           "       [--dump-ram] [--free a[&m][,!b[&m]...]@v[-w]] [--busy-input MASK[+MASK...]/P]\n"
           "       [--idle a[&m][,!b...]] [--hold a[&m][,!b...]:MASK/N[@t]] [--settle n] [--walker tile,step[/MASK]]\n"
           "       [--walk t:U137,R106,W70,...]\n"
           "                       runs the game headless (a title ID such as ULUS10560, or a\n"
           "                       decrypted EBOOT.BIN) for at most n instructions, then says\n"
           "                       where and why it stopped and saves <data>/boot.png;\n"
           "                       --vblanks: stop (successfully) after v vblanks;\n"
           "                       --shots: a screenshot every v vblanks (from --shot-from) in\n"
           "                       <data>/shots; --input: buttons (PSP_CTRL_* bits, hex) held\n"
           "                       from vblank a to b (a-b:MASK/P[/H]: pressed for the first H,\n"
           "                       half by default, of every P vblanks); --trace-hle: every\n"
           "                       system call and GE\n"
           "                       primitive in the log (from vblank v with --trace-from);\n"
           "                       runs the recompiled code when there is one (--interp: not)\n"
           "                       and says how much of the run it covered; --draw-from: draw\n"
           "                       no pixels before vblank v (faster; the game runs the same);\n"
           "                       --wav f: the sound as a WAV file, and how much of it is\n"
           "                       not silent;\n"
           "                       --skip-movies: every movie ends as soon as it starts;\n"
           "                       --game-font: sharp text (the text drawn again at 2x with\n"
           "                       the new fonts; the screenshots are 960x544);\n"
           "                       --watch addr: the 16 bytes at addr (hex) printed at each\n"
           "                       screenshot; --dump-ram: the guest RAM saved with each\n"
           "                       screenshot (vNNNNNN.ram); --free: from vblank v, --input's\n"
           "                       clock only runs while the word at each a (hex, masked by m)\n"
           "                       is non-zero and at each !b zero, and --busy-input's pulses\n"
           "                       play otherwise (one every P vblanks, each mask in turn;\n"
           "                       --idle, up to 4 times: none while its words, read as\n"
           "                       --free's, all match; --hold: MASK held with the pulses for the\n"
           "                       first N vblanks its words match, from clock t (L+R in\n"
           "                       battle: flee);\n"
           "                       --settle: none for n vblanks after\n"
           "                       --walker's tile jumps, a map change);\n"
           "                       from clock w the timeline runs every vblank again;\n"
           "                       --walk: at clock t the timeline waits while the player walks\n"
           "                       each leg (U137: up until the tile's y is 137; a leg also\n"
           "                       ends on a map change or against a wall), steered by the tile\n"
           "                       at --walker's tile (x, y as u16) and its step byte (non-zero\n"
           "                       while a step is under way), MASK held too\n");
    printf("                       (u137: exact, a step too far is walked back; W70: wait out 70\n"
           "                       vblanks of control, after a scene or a ladder)\n");
    /* two strings: C99 promises only 4095 characters in one */
    printf("  recompile <ver|elf> [--recomp-dir d]\n"
           "                       the game's code as C, built by rw-tcc into\n"
           "                       <data>/recomp/<code hash> (with what earlier boots learned)\n"
           "  disasm <ver|elf> <addr|+offset> [count]\n"
           "                       the loaded game's code, naming the imported functions called\n"
           "  set-games-folder <f> where the launcher looks for dumps\n"
           "  launcher-list [f]    the supported versions and their state, as the launcher shows them\n"
           "  prepare [version]    recompile a version (or every one found and not recompiled yet),\n"
           "                       with its launcher picture; the stamp is written last\n"
           "  prepare --setup --game=<dump> --eboot=<EBOOT.BIN>   RecompLauncher's setup step: checks\n"
           "                       both, copies them to <games>/<version>/, recompiles, writes\n"
           "                       <data>/prepared.txt last (prints progress and wrong-input lines)\n"
           "  launcher-shot ...    a PNG of the launcher (launcher-shot --help)\n"
           "  overlay-shot ...     a PNG of the F1 overlay (overlay-shot --help)\n");
}

int launcher_cli(int argc, char **argv)
{
    const char *cmd = argc > 0 ? argv[0] : "help";
    (void)remembered_portable;
    if (strcmp(cmd, "help") == 0) { help(); return 0; }
    if (strcmp(cmd, "version") == 0) { printf("rw %s\n", RW_VERSION_STRING); return 0; }
    if (strcmp(cmd, "info") == 0) {   /* the release smoke tests read the data folder from it */
        char games[RW_PATH_MAX];
        launcher_games_dir(NULL, games, sizeof games);
        printf("version : %s\n", RW_VERSION_STRING);
        printf("data    : %s%s\n", paths_data_dir(), paths_is_portable() ? " (portable)" : "");
        printf("logs    : %s\n", paths_log_dir());
        printf("built   : %s\n", paths_built_dir());
        printf("games   : %s\n", games);
        return 0;
    }
    if (strcmp(cmd, "scan") == 0) {
        char dir[RW_PATH_MAX];
        int n;
        launcher_games_dir(argc > 1 ? argv[1] : NULL, dir, sizeof dir);
        printf("games folder: %s\n", dir);
        n = launcher_scan(dir, true);
        if (!n) printf("no dumps found\n");
        return 0;
    }
    if (strcmp(cmd, "identify") == 0 && argc > 1) return cmd_identify(argv[1]);
    if (strcmp(cmd, "verify") == 0 && argc > 1) return cmd_verify(argv[1]);
    if (strcmp(cmd, "extract") == 0 && argc > 1) return cmd_extract(argv[1], argc > 2 ? argv[2] : NULL);
    if (strcmp(cmd, "manifest") == 0 && argc > 1) return cmd_manifest(argv[1]);
    if (strcmp(cmd, "movie") == 0 && argc > 1) return cmd_movie(argv[1], argc > 2 ? argv[2] : NULL);
    if (strcmp(cmd, "boot") == 0 && argc > 1) return cmd_boot(argc, argv);
    if (strcmp(cmd, "disasm") == 0 && argc > 2) return cmd_disasm(argc, argv);
    if (strcmp(cmd, "recompile") == 0 && argc > 1) return cmd_recompile(argc, argv);
    if (strcmp(cmd, "set-games-folder") == 0 && argc > 1) {
        config c;
        config_init(&c);
        config_load(&c, launcher_config_path());
        config_set(&c, "games_dir", argv[1]);
        if (!config_save(&c, launcher_config_path())) {
            fprintf(stderr, "could not save %s\n", launcher_config_path());
            config_free(&c);
            return 1;
        }
        config_free(&c);
        printf("games folder: %s\n", argv[1]);
        return 0;
    }
    if (strcmp(cmd, "launcher-list") == 0) return list_versions(argc > 1 ? argv[1] : NULL);
    if (strcmp(cmd, "prepare") == 0) return prepare_versions(argc, argv);
    if (strcmp(cmd, "launcher-shot") == 0) return launcher_shot(argc - 1, argv + 1);
    if (strcmp(cmd, "overlay-shot") == 0) {
        /* the host's runtime answers, fixed so the picture is the same everywhere */
        static char folder[RW_PATH_MAX + 16];
        const char *texts[] = {folder, "save_stats=No saves found", NULL};
        static const char *const lists[] = {"display_modes=Desktop|desktop", "refresh_rates=Display|display", NULL};
        ovs_fixture fx;
        char saves[RW_PATH_MAX];
        fs_join(saves, paths_data_dir(), "memstick");
        snprintf(folder, sizeof folder, "save_folder=%s", saves);
        fx.texts = texts;
        fx.lists = lists;
        fx.pads = NULL;
        return ovs_run(rw_overlay_json, rw_overlay_json_len, &fx, argc - 1, argv + 1);
    }
    fprintf(stderr, "unknown command: %s (rw --cli help)\n", cmd);
    return 2;
}
