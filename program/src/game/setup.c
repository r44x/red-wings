/* RecompLauncher's setup step (setup.h). The player's files may live anywhere and may go away after setup
   (keeps_copy), and the game reads its disc while it plays, so both are copied into the games folder:
   <games>/<title ID>/<title ID>.iso or .chd, or disc/ for a folder of the disc's files, and EBOOT.BIN.
   Each copy goes to a ".part" name first and is renamed when complete; prepared.txt is written last. */
#include "game/setup.h"
#include "core/fs.h"
#include "core/log.h"
#include "core/paths.h"
#include "formats/psp_disc.h"
#include "formats/psp_elf.h"
#include "games/library.h"
#include "launcher/launcher.h"
#include "launcher/launcher_provider.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define COPY_FROM 0.02f   /* the progress bar: copying, then recompiling */
#define COPY_TO 0.40f
#define BUILD_FROM 0.42f
#define BUILD_TO 0.98f

static void progress(float done, const char *what)
{
    printf("progress %.3f %s\n", (double)done, what);
    fflush(stdout);
}

/* A picked file that is wrong: Easy Setup reopens that row. Printed last, since the player sees the
   last lines. */
static int wrong_input(const char *input, const char *reason)
{
    printf("wrong-input %s %s\n", input, reason);
    fflush(stdout);
    LOGW(SUB_LAUNCHER, "setup: %s: %s", input, reason);
    return 1;
}

static int failed(const char *reason)
{
    printf("%s\n", reason);
    fflush(stdout);
    LOGE(SUB_LAUNCHER, "setup: %s", reason);
    return 1;
}

/* ---- copying ------------------------------------------------------------------------------------ */

typedef struct {
    int64_t total, done;
    int shown;         /* the last whole percent printed */
    bool ok;
} copy_ctx;

static void copy_progress(copy_ctx *c)
{
    int pct = c->total > 0 ? (int)(c->done * 100 / c->total) : 100;
    if (pct != c->shown) {
        char what[64];
        c->shown = pct;
        snprintf(what, sizeof what, "Copying your game (%d%%)", pct);
        progress(COPY_FROM + (COPY_TO - COPY_FROM) * (float)pct / 100.0f, what);
    }
}

static bool copy_file(const char *from, const char *to, copy_ctx *c)
{
    static uint8_t buf[4 << 20];
    FILE *in = fs_open(from, "rb"), *out;
    size_t n;
    bool ok = true;
    if (!in) return false;
    out = fs_open(to, "wb");
    if (!out) { fclose(in); return false; }
    while ((n = fread(buf, 1, sizeof buf, in)) > 0) {
        if (fwrite(buf, 1, n, out) != n) { ok = false; break; }
        c->done += (int64_t)n;
        copy_progress(c);
    }
    if (ferror(in)) ok = false;
    fclose(in);
    if (fclose(out) != 0) ok = false;
    if (!ok) fs_remove(to);
    return ok;
}

typedef struct { const char *from, *to; copy_ctx *c; } tree_ctx;

static bool size_cb(const char *name, bool is_dir, void *user);

static int64_t tree_size(const char *dir)
{
    int64_t total = 0;
    struct { const char *dir; int64_t *total; } s = {dir, &total};
    fs_list_dir(dir, size_cb, &s);
    return total;
}

static bool size_cb(const char *name, bool is_dir, void *user)
{
    struct { const char *dir; int64_t *total; } *s = user;
    char path[RW_PATH_MAX];
    if (!fs_join(path, s->dir, name)) return true;
    if (is_dir) *s->total += tree_size(path);
    else if (fs_size(path) > 0) *s->total += fs_size(path);
    return true;
}

static bool copy_tree(const char *from, const char *to, copy_ctx *c);

static bool copy_tree_cb(const char *name, bool is_dir, void *user)
{
    tree_ctx *t = user;
    char a[RW_PATH_MAX], b[RW_PATH_MAX];
    if (!fs_join(a, t->from, name) || !fs_join(b, t->to, name)) { t->c->ok = false; return false; }
    if (is_dir ? !copy_tree(a, b, t->c) : !copy_file(a, b, t->c)) { t->c->ok = false; return false; }
    return true;
}

static bool copy_tree(const char *from, const char *to, copy_ctx *c)
{
    tree_ctx t = {from, to, c};
    if (!fs_mkdirs(to)) return false;
    fs_list_dir(from, copy_tree_cb, &t);
    return c->ok;
}

/* Only ever called on the copies this file makes (<games>/<title ID>/disc and disc.part). */
static void remove_tree(const char *dir);

static bool remove_cb(const char *name, bool is_dir, void *user)
{
    char path[RW_PATH_MAX];
    if (!fs_join(path, (const char *)user, name)) return true;
    if (is_dir) remove_tree(path);
    else fs_remove(path);
    return true;
}

static void remove_tree(const char *dir)
{
    if (!fs_is_dir(dir)) return;
    fs_list_dir(dir, remove_cb, (void *)dir);
    fs_rmdir(dir);
}

static bool same_path(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        char x = *a == '\\' ? '/' : *a, y = *b == '\\' ? '/' : *b;
        if (x >= 'A' && x <= 'Z') x = (char)(x - 'A' + 'a');   /* Windows paths ignore case */
        if (y >= 'A' && y <= 'Z') y = (char)(y - 'A' + 'a');
        if (x != y) return false;
    }
    return *a == *b;
}

/* The copy of the disc in dir: one of <id>.iso, <id>.chd, disc/; the others are removed. */
static bool copy_disc(const char *src, dump_kind kind, const char *dir, const char *id, copy_ctx *c, char *err, size_t cap)
{
    char iso[RW_PATH_MAX], chd[RW_PATH_MAX], folder[RW_PATH_MAX], part[RW_PATH_MAX], name[64];
    const char *dst;
    snprintf(name, sizeof name, "%s.iso", id);
    fs_join(iso, dir, name);
    snprintf(name, sizeof name, "%s.chd", id);
    fs_join(chd, dir, name);
    fs_join(folder, dir, "disc");
    dst = kind == DUMP_FOLDER ? folder : kind == DUMP_CHD ? chd : iso;
    if (same_path(src, dst)) return true;   /* already our copy */
    /* another format of the same version, from an earlier setup */
    if (dst != iso) fs_remove(iso);
    if (dst != chd) fs_remove(chd);
    if (dst != folder) remove_tree(folder);
    snprintf(part, sizeof part, "%s.part", dst);
    if (kind == DUMP_FOLDER) {
        remove_tree(part);
        if (!copy_tree(src, part, c)) { remove_tree(part); snprintf(err, cap, "Couldn't copy the disc's files to %s.", dir); return false; }
        remove_tree(folder);
    } else {
        if (fs_is_file(dst) && fs_size(dst) == fs_size(src)) {   /* copied by an earlier setup */
            c->done += fs_size(src);
            return true;
        }
        if (!copy_file(src, part, c)) { snprintf(err, cap, "Couldn't copy the disc to %s (is the disk full?).", dir); return false; }
    }
    if (!fs_rename(part, dst)) { snprintf(err, cap, "Couldn't finish the copy in %s.", dir); return false; }
    return true;
}

/* ---- the step ----------------------------------------------------------------------------------- */

bool setup_wanted(int argc, char **argv)
{
    for (int i = 0; i < argc; i++)
        if (strcmp(argv[i], "--setup") == 0) return true;
    return false;
}

static void read_prepared(const char *path, char *id, size_t cap)
{
    FILE *f = fs_open(path, "rb");
    size_t n = 0;
    id[0] = 0;
    if (!f) return;
    n = fread(id, 1, cap - 1, f);
    fclose(f);
    id[n] = 0;
    id[strcspn(id, "\r\n \t")] = 0;
}

static void build_progress(void *ctx, float done, const char *what)
{
    (void)ctx;
    progress(BUILD_FROM + (BUILD_TO - BUILD_FROM) * done, what ? what : "");
}

int setup_run(int argc, char **argv)
{
    const char *game = NULL, *eboot = NULL;
    char games[RW_PATH_MAX], stamp[RW_PATH_MAX], part[RW_PATH_MAX], dir[RW_PATH_MAX], id[32], err[256];
    char msg[400], note[256];
    const rw_version *ver = NULL, *ever = NULL;
    const char *why = NULL;
    psp_disc d;
    dump_kind kind = DUMP_ISO;
    bool have_disc = false, disc_has_elf = false;
    static lv_entry e[LV_MAX_ENTRIES];
    const launcher_provider *p = launcher_provider_active();
    lv_entry *mine = NULL;
    copy_ctx c = {0, 0, -1, true};
    FILE *f;
    int n;

    for (int i = 0; i < argc; i++) {
        if (strncmp(argv[i], "--game=", 7) == 0 && argv[i][7]) game = argv[i] + 7;
        else if (strncmp(argv[i], "--eboot=", 8) == 0 && argv[i][8]) eboot = argv[i] + 8;
        else if (strcmp(argv[i], "--setup") != 0) { fprintf(stderr, "prepare --setup: unknown option %s\n", argv[i]); return 2; }
    }
    launcher_games_dir(NULL, games, sizeof games);
    fs_join(stamp, paths_data_dir(), "prepared.txt");
    read_prepared(stamp, id, sizeof id);
    progress(0.01f, "Checking your files");

    /* the disc */
    if (game) {
        if (!fs_is_file(game) && !fs_is_dir(game)) {
            snprintf(msg, sizeof msg, "%s wasn't found.", game);
            return wrong_input("game", msg);
        }
        if (!psp_disc_open(&d, game, err, sizeof err)) return wrong_input("game", err);
        ver = d.ver;
        kind = d.kind;
        disc_has_elf = d.eboot_decrypted;
        if (!ver) {
            if (d.same_id)
                snprintf(msg, sizeof msg, "This is a build of %s that Red Wings doesn't know (EBOOT.BIN %s). Use the retail USA, Europe or Japan disc.",
                         d.same_id->name, d.eboot_sha1);
            else
                snprintf(msg, sizeof msg, "This is %s \"%s\", not Final Fantasy IV: The Complete Collection.", d.disc_id, d.title);
            psp_disc_close(&d);
            return wrong_input("game", msg);
        }
        psp_disc_close(&d);
        have_disc = true;
        LOGI(SUB_LAUNCHER, "setup: disc %s is %s", game, ver->name);
    }

    /* the decrypted EBOOT.BIN */
    if (eboot) {
        if (!fs_is_file(eboot)) {
            snprintf(msg, sizeof msg, "%s wasn't found.", eboot);
            return wrong_input("eboot", msg);
        }
        if (psp_container_sniff(eboot))
            return wrong_input("eboot", "This EBOOT.BIN is still encrypted. Decrypt the EBOOT.BIN of your own disc with your decryption tool, and pick the file it writes.");
        if (!psp_elf_sniff(eboot))
            return wrong_input("eboot", "This isn't a decrypted EBOOT.BIN (one starts with ELF). Decrypt the EBOOT.BIN of your own disc with your decryption tool, and pick the file it writes.");
        ever = library_identify_elf_why(eboot, note, sizeof note, &why);
        if (!ever) {
            LOGW(SUB_LAUNCHER, "setup: %s: %s", eboot, note);
            snprintf(msg, sizeof msg, "This isn't a decrypted EBOOT.BIN Red Wings knows: %s.", why ? why : note);
            return wrong_input("eboot", msg);
        }
        if (ver && ever != ver) {
            snprintf(msg, sizeof msg, "This EBOOT.BIN is from %s, but your disc is %s. Pick the one decrypted from this disc.",
                     ever->name, ver->name);
            return wrong_input("eboot", msg);
        }
        if (!ver) ver = ever;
    }

    /* without the disc (a rerun from our own copy): the version set up last */
    if (!ver && id[0]) ver = versions_by_id(id);
    if (!ver) return failed("Nothing to set up: pick your disc and its decrypted EBOOT.BIN.");
    snprintf(id, sizeof id, "%s", ver->id);
    fs_remove(stamp);   /* a setup cut short never looks finished */

    if (!fs_join(dir, games, id) || !fs_mkdirs(dir)) {
        snprintf(msg, sizeof msg, "Couldn't make the folder %s.", dir);
        return failed(msg);
    }
    if (have_disc && !eboot && !disc_has_elf) {
        char mine_elf[RW_PATH_MAX];
        fs_join(mine_elf, dir, "EBOOT.BIN");
        /* RecompLauncher asks for the EBOOT.BIN only with an .iso or .chd: a folder must hold it */
        if (!fs_is_file(mine_elf))
            return kind == DUMP_FOLDER
                ? wrong_input("game", "This folder has no decrypted EBOOT.BIN. Decrypt it into the folder (PSP_GAME/SYSDIR/EBOOT.BIN.dec) with your decryption tool, or pick the disc's .iso and its decrypted EBOOT.BIN.")
                : wrong_input("eboot", "Pick the decrypted EBOOT.BIN of your disc.");
    }

    /* the copies */
    if (have_disc) c.total += kind == DUMP_FOLDER ? tree_size(game) : fs_size(game);
    if (eboot) c.total += fs_size(eboot);
    copy_progress(&c);
    if (have_disc && !copy_disc(game, kind, dir, id, &c, err, sizeof err)) return failed(err);
    if (eboot) {
        char dst[RW_PATH_MAX];
        fs_join(dst, dir, "EBOOT.BIN");
        if (!same_path(eboot, dst)) {
            snprintf(part, sizeof part, "%s.part", dst);
            if (!copy_file(eboot, part, &c) || !fs_rename(part, dst)) {
                fs_remove(part);
                snprintf(msg, sizeof msg, "Couldn't copy the EBOOT.BIN to %s.", dir);
                return failed(msg);
            }
        }
    }
    c.done = c.total;
    copy_progress(&c);

    /* recompile, as the launcher's Recompile does */
    n = p->scan ? p->scan(p->user, games, NULL, NULL, e, LV_MAX_ENTRIES) : 0;
    for (int i = 0; i < n; i++)
        if (strcmp(e[i].id, id) == 0) mine = &e[i];
    if (!mine || (mine->state != LV_READY && mine->state != LV_NOT_RECOMPILED)) {
        snprintf(msg, sizeof msg, "%s", mine && mine->problem[0] ? mine->problem
                                          : "The copied game wasn't found. Set the game up again and pick your disc.");
        return failed(msg);
    }
    err[0] = 0;
    if (!p->prepare || !p->prepare(p->user, mine, build_progress, NULL, err, sizeof err)) {
        snprintf(msg, sizeof msg, "Recompiling failed: %s", err[0] ? err : "see logs/rw.log.");
        return failed(msg);
    }

    /* the stamp, last */
    snprintf(part, sizeof part, "%s.part", stamp);
    f = fs_open(part, "wb");
    if (f) {
        bool ok = fprintf(f, "%s\n", id) > 0;
        ok = fclose(f) == 0 && ok;
        if (!ok || !fs_rename(part, stamp)) {
            fs_remove(part);
            f = NULL;
        }
    }
    if (!f) return failed("Couldn't write prepared.txt in the data folder.");
    LOGI(SUB_LAUNCHER, "setup: %s ready", id);
    progress(1.0f, "Done");
    return 0;
}
