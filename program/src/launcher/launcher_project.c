/* Red Wings' launcher provider (launcher_provider.h, docs/LAUNCHER.md): the three versions of Final
   Fantasy IV: The Complete Collection, recognised by content in the games folder (games/library.c).
     scan     a version is Ready when its prepared.ini is there for this code generator and its
              recompiled library still exists; Not recompiled when its dump and its decrypted
              EBOOT.BIN are both found; Can't recompile when only one of the two is; else Not found
     prepare  recompiles the game's code (recomp/), saves the disc's ICON0.PNG as the picture, and
              writes <built>/<id>/prepared.ini last
     play     the game window (game/game_window.c) */
#include "launcher/launcher_provider.h"

#include "core/config.h"
#include "core/log.h"
#include "core/paths.h"
#include "formats/png_read.h"
#include "formats/psp_disc.h"
#include "game/game_window.h"
#include "games/library.h"
#include "recomp/recomp.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GAME_NAME "Final Fantasy IV: The Complete Collection"

static int (*runner)(const game_args *a);
static char games_dir_seen[RW_PATH_MAX];   /* prepare and play always scan first (launcher_cli.c) */

void launcher_project_set_runner(int (*run)(const game_args *a)) { runner = run; }

static void stamp_path(const char *id, char *out, size_t cap)
{
    char dir[RW_PATH_MAX];
    fs_join(dir, paths_built_dir(), id);
    if (!fs_join(out, dir, "prepared.ini")) out[0] = 0;
    (void)cap;
}

/* Ready: the stamp names this code generator and a library that is still there. */
static bool prepared(const char *id)
{
    char path[RW_PATH_MAX], want[16];
    config c;
    bool ok;
    stamp_path(id, path, sizeof path);
    if (!path[0] || !fs_is_file(path)) return false;
    config_init(&c);
    config_load(&c, path);
    snprintf(want, sizeof want, "%d", RW_CODEGEN_VERSION);
    ok = strcmp(config_get(&c, "codegen", ""), want) == 0 &&
         recomp_built(config_get(&c, "recomp_dir", ""), config_get(&c, "build_id", ""));
    config_free(&c);
    return ok;
}

/* "ULUS10560" -> "ULUS-10560", the code printed on the case */
static void product_code(const char *id, char *out, size_t cap)
{
    snprintf(out, cap, "%.4s-%s", id, strlen(id) > 4 ? id + 4 : "");
}

typedef struct {
    void (*progress)(void *ctx, float done, const char *what);
    void *ctx;
} scan_report;

/* Each dump or EBOOT.BIN once it has been read (hashing a dump is the slow part). The total isn't
   known ahead, so no share: the launcher shows the text without a bar. */
static void scan_file(const char *path, bool is_elf, const rw_version *ver, const char *note, void *user)
{
    const scan_report *r = user;
    const char *name = path + strlen(path);
    char what[160];
    (void)is_elf;
    (void)ver;
    (void)note;
    while (name > path && name[-1] != '/' && name[-1] != '\\') name--;
    snprintf(what, sizeof what, "Checked %s", name);
    r->progress(r->ctx, 0, what);
}

/* The version RecompLauncher's setup step set up last (<data>/prepared.txt, game/setup.c), "" if none. */
static void read_set_up(char *id, size_t cap)
{
    char path[RW_PATH_MAX];
    FILE *f;
    size_t n;
    id[0] = 0;
    if (!fs_join(path, paths_data_dir(), "prepared.txt") || !(f = fs_open(path, "rb"))) return;
    n = fread(id, 1, cap - 1, f);
    fclose(f);
    id[n] = 0;
    id[strcspn(id, "\r\n \t")] = 0;
}

/* A file that looked like a dump but can't be used, said in plain words on every cartridge missing its
   dump: a modified Japanese disc next to a USA EBOOT.BIN is the reason the USA one has none. */
static bool dump_miss(const library *lib, char *out, size_t cap)
{
    if (!lib->stray_dump[0]) return false;
    snprintf(out, cap, "%.48s can't be used: %.96s.", fs_basename(lib->stray_dump), lib->stray_dump_why);
    return true;
}

static int scan(void *user, const char *games_dir, void (*progress)(void *ctx, float done, const char *what), void *ctx,
                lv_entry *out, int cap)
{
    static library lib;
    char set_up[32];
    scan_report report = {progress, ctx};
    int n = 0;
    (void)user;
    snprintf(games_dir_seen, sizeof games_dir_seen, "%s", games_dir);
    read_set_up(set_up, sizeof set_up);
    library_scan(&lib, games_dir, progress ? scan_file : NULL, &report);
    for (int i = 0; i < rw_version_count && n < cap; i++) {
        const rw_version *ver = &rw_versions[i];
        const library_version *v = library_find(&lib, ver);
        lv_entry *e = &out[n++];
        const char *space = strchr(ver->name, ' ');
        memset(e, 0, sizeof *e);
        snprintf(e->id, sizeof e->id, "%s", ver->id);
        snprintf(e->release, sizeof e->release, "%s", ver->id);
        snprintf(e->name, sizeof e->name, "%s", GAME_NAME);
        snprintf(e->version, sizeof e->version, "%s", ver->disc_version ? ver->disc_version : "");
        /* "Japan 1.01" -> "Japan" */
        snprintf(e->region, sizeof e->region, "%.*s", space ? (int)(space - ver->name) : (int)strlen(ver->name), ver->name);
        if (strcmp(e->region, "USA") == 0) snprintf(e->region, sizeof e->region, "%s", "America");
        product_code(ver->disc_id ? ver->disc_id : ver->id, e->product_code, sizeof e->product_code);
        if (v && v->dump[0])
            snprintf(e->format, sizeof e->format, "%s", v->dump_is_folder ? "Disc folder"
                                                       : fs_has_ext(v->dump, ".chd") ? "CHD" : "ISO");
        else
            snprintf(e->format, sizeof e->format, "%s", "UMD or PSN");
        e->order = strcmp(e->id, set_up) == 0 ? 2 : 1;   /* --play without an id plays it */
        e->untested = true;   /* nobody has played one through yet */
        e->pic_w = 144;       /* a PSP ICON0.PNG */
        e->pic_h = 80;
        launcher_picture_path(e->id, e->picture, sizeof e->picture);
        if (v && library_ready(v)) {
            e->state = prepared(e->id) ? LV_READY : LV_NOT_RECOMPILED;
        } else if (v && v->dump[0]) {
            const rw_version *other = NULL;
            for (int k = 0; k < lib.n && !other; k++)
                if (lib.v[k].ver != ver && lib.v[k].elf[0]) other = lib.v[k].ver;
            e->state = LV_CANT_RECOMPILE;
            /* say what was found, so a wrong file isn't taken for a missing one */
            if (other)
                snprintf(e->problem, sizeof e->problem, "The EBOOT.BIN found is %s's, not this version's.", other->name);
            else if (lib.stray[0])
                snprintf(e->problem, sizeof e->problem, "%.48s can't be used: %.96s.", fs_basename(lib.stray), lib.stray_why);
            else
                snprintf(e->problem, sizeof e->problem, "%s",
                         "The decrypted EBOOT.BIN of this version is missing. Decrypt it from your dump and put it in the games folder.");
        } else if (v && v->elf[0]) {
            e->state = LV_CANT_RECOMPILE;
            if (!dump_miss(&lib, e->problem, sizeof e->problem))
                snprintf(e->problem, sizeof e->problem, "%s", "The game's dump (ISO, CHD or disc folder) is missing from the games folder.");
        } else {
            e->state = LV_NOT_FOUND;
            if (dump_miss(&lib, e->problem, sizeof e->problem))
                continue;
            if (lib.stray[0]) {
                snprintf(e->problem, sizeof e->problem, "%.48s can't be used: %.96s.", fs_basename(lib.stray), lib.stray_why);
            } else {
                snprintf(e->problem, sizeof e->problem, "%s",
                         "Put your dump of this version and its decrypted EBOOT.BIN in the games folder.");
            }
        }
    }
    return n;
}

static bool find_files(const char *id, char *elf, char *dump, size_t cap)
{
    static library lib;
    const rw_version *ver = versions_by_id(id);
    const library_version *v;
    library_scan(&lib, games_dir_seen, NULL, NULL);
    v = ver ? library_find(&lib, ver) : NULL;
    if (!v || !library_ready(v)) return false;
    snprintf(elf, cap, "%s", v->elf);
    snprintf(dump, cap, "%s", v->dump);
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

/* The disc's own icon (PSP_GAME/ICON0.PNG, 144 x 80). A failure only means the drawn tile. */
static void save_icon(const char *id, const char *dump)
{
    psp_disc d;
    char err[200];
    size_t n = 0;
    uint8_t *png, *rgba = NULL;
    int w = 0, h = 0;
    if (!psp_disc_open(&d, dump, err, sizeof err)) {
        LOGW(SUB_LAUNCHER, "%s: no picture (%s)", id, err);
        return;
    }
    png = iso_read_file(&d.fs, "PSP_GAME/ICON0.PNG", 1u << 20, &n);
    if (png) rgba = png_read_rgba(png, n, &w, &h);
    if (rgba) launcher_save_picture(id, rgba, w, h);
    else LOGW(SUB_LAUNCHER, "%s: no picture (ICON0.PNG %s)", id, png ? "not readable" : "missing");
    free(rgba);
    free(png);
    psp_disc_close(&d);
}

static bool prepare(void *user, const lv_entry *e, void (*progress)(void *ctx, float done, const char *what), void *ctx,
                    char *err, size_t cap)
{
    char elf_path[RW_PATH_MAX], dump[RW_PATH_MAX], dir[RW_PATH_MAX], build_id[64], stamp[RW_PATH_MAX], base[RW_PATH_MAX];
    char msg[400], v[16];
    size_t n = 0;
    uint8_t *elf;
    psp *p;
    cg_stats st;
    config c;
    bool ok;
    (void)user;
    stamp_path(e->id, stamp, sizeof stamp);
    fs_remove(stamp);   /* a half-finished preparation is never taken for a finished one */
    progress(ctx, 0.02f, "Finding the game's files");
    if (!find_files(e->id, elf_path, dump, sizeof elf_path)) {
        snprintf(err, cap, "%s", "the dump or the decrypted EBOOT.BIN is no longer in the games folder");
        return false;
    }
    progress(ctx, 0.05f, "Loading the game's code");
    elf = read_all(elf_path, &n);
    p = elf ? psp_create() : NULL;
    if (!p || !psp_load(p, elf, n, NULL, NULL, msg, sizeof msg)) {
        snprintf(err, cap, "can't load %s", elf_path);
        free(elf);
        psp_destroy(p);
        return false;
    }
    free(elf);
    if (!recomp_paths(p, dir, sizeof dir, build_id, sizeof build_id)) {
        snprintf(err, cap, "%s", "the data folder's path is too long");
        psp_destroy(p);
        return false;
    }
    progress(ctx, 0.10f, "Recompiling the game's code");
    ok = recomp_built(dir, build_id) || recomp_build(p, dir, &st, msg, sizeof msg);
    psp_destroy(p);
    if (!ok) {
        snprintf(err, cap, "recompiling failed: %s", msg);
        return false;
    }
    progress(ctx, 0.92f, "Saving the picture");
    save_icon(e->id, dump);
    progress(ctx, 0.97f, "Finishing");
    fs_join(base, paths_built_dir(), e->id);
    fs_mkdirs(base);
    config_init(&c);
    snprintf(v, sizeof v, "%d", RW_CODEGEN_VERSION);
    config_set(&c, "version", e->id);
    config_set(&c, "codegen", v);
    config_set(&c, "recomp_dir", dir);
    config_set(&c, "build_id", build_id);
    ok = config_save(&c, stamp);   /* last */
    config_free(&c);
    if (!ok) {
        snprintf(err, cap, "can't write %s", stamp);
        return false;
    }
    progress(ctx, 1.0f, "Done");
    return true;
}

static int play(void *user, const lv_entry *e)
{
    char elf[RW_PATH_MAX], dump[RW_PATH_MAX], stamp[RW_PATH_MAX];
    game_args a;
    (void)user;
    if (!find_files(e->id, elf, dump, sizeof elf)) {
        LOGE(SUB_LAUNCHER, "%s: the dump or the decrypted EBOOT.BIN is missing", e->id);
        return 3;
    }
    stamp_path(e->id, stamp, sizeof stamp);
    a.title_id = e->id;
    a.elf = elf;
    a.dump = dump;
    a.stamp = stamp;
    if (!runner) {
        LOGE(SUB_LAUNCHER, "%s: no game window in this program", e->id);
        return 1;
    }
    return runner(&a);
}

const launcher_provider *launcher_project(void)
{
    static const launcher_provider p = {NULL, scan, prepare, play, NULL, NULL, NULL};
    return &p;
}
