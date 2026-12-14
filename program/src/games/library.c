#include "games/library.h"

#include "formats/disc_folder.h"
#include "formats/psp_disc.h"
#include "formats/psp_elf.h"

#include <stdio.h>
#include <string.h>

static library_version *slot(library *lib, const rw_version *ver)
{
    for (int i = 0; i < lib->n; i++)
        if (lib->v[i].ver == ver) return &lib->v[i];
    if (lib->n == LIBRARY_MAX) return NULL;
    memset(&lib->v[lib->n], 0, sizeof lib->v[0]);
    lib->v[lib->n].ver = ver;
    return &lib->v[lib->n++];
}

/* Decryption tools may write the whole decrypted block: the ELF, then up to 15 bytes of padding to
   the cipher's 16-byte blocks (USA: ELF 3,752,069 bytes in a 3,752,080-byte block). Allow a little more. */
#define ELF_TAIL_MAX 4096u

const rw_version *library_identify_elf_why(const char *path, char *note, size_t cap, const char **why)
{
    psp_elf_info info;
    char err[128], hex[41];
    const rw_version *ver;
    if (why) *why = NULL;
    if (!psp_elf_identify(path, &info, err, sizeof err)) {
        snprintf(note, cap, "ELF, %s", err);
        if (why) *why = "not a PSP program";
        return NULL;
    }
    ver = versions_by_elf(info.sha1);
    if (ver) {
        snprintf(note, cap, "decrypted EBOOT.BIN of %s (recognised)", ver->name);
        return ver;
    }
    for (int i = 0; i < rw_version_count; i++) {
        const rw_version *k = &rw_versions[i];
        if (!k->elf_sha1 || !k->elf_size || info.size <= k->elf_size || info.size - k->elf_size > ELF_TAIL_MAX) continue;
        if (psp_elf_prefix_sha1(path, k->elf_size, hex) && strcmp(hex, k->elf_sha1) == 0) {
            snprintf(note, cap, "decrypted EBOOT.BIN of %s (recognised; the %u bytes after it are left out)", k->name,
                     (unsigned)(info.size - k->elf_size));
            return k;
        }
    }
    if ((ver = versions_by_elf_size(info.size)) != NULL) {
        snprintf(note, cap, "the size of %s's decrypted EBOOT.BIN, but different content (SHA-1 %s): a bad decryption?",
                 ver->name, info.sha1);
        if (why) *why = "it's a bad decryption";
    } else {
        snprintf(note, cap, "ELF \"%s\", not a known decrypted EBOOT.BIN (%u bytes, SHA-1 %s)", info.module_name,
                 (unsigned)info.size, info.sha1);
        if (why) *why = strcmp(info.module_name, "MYTHREAD-MAIN") == 0 ? "it's a bad decryption" : "it's another program";
    }
    return NULL;
}

const rw_version *library_identify_elf(const char *path, char *note, size_t cap)
{
    return library_identify_elf_why(path, note, cap, NULL);
}

/* the closest miss wins: a higher rank, or the first of the same rank */
static void stray(library *lib, const char *path, int rank, const char *why)
{
    if (rank <= lib->stray_rank) return;
    snprintf(lib->stray, sizeof lib->stray, "%s", path);
    snprintf(lib->stray_why, sizeof lib->stray_why, "%s", why);
    lib->stray_rank = rank;
}

static void stray_dump(library *lib, const char *path, int rank, const char *why)
{
    if (rank <= lib->stray_dump_rank) return;
    snprintf(lib->stray_dump, sizeof lib->stray_dump, "%s", path);
    snprintf(lib->stray_dump_why, sizeof lib->stray_dump_why, "%s", why);
    lib->stray_dump_rank = rank;
}

/* A file named like a program that is neither an ELF nor a ~PSP container: what it is instead, in plain
   words, or NULL for a file of another kind (only these names are looked at, outside disc folders). */
static const char *odd_program(const char *path)
{
    static const char *const ext[] = {".bin", ".dec", ".elf", ".prx", ".pbp"};
    uint8_t b[4096];
    size_t n;
    bool named = false, blank = true;
    FILE *f;
    for (size_t i = 0; i < sizeof ext / sizeof ext[0]; i++) named = named || fs_has_ext(path, ext[i]);
    if (!named || !(f = fs_open(path, "rb"))) return NULL;
    n = fread(b, 1, sizeof b, f);
    fclose(f);
    if (n == 0) return "it's empty";
    for (size_t i = 0; i < n; i++) blank = blank && b[i] == 0;
    if (blank) return "it's all zeros, like the disc's BOOT.BIN";
    if (n >= 4 && memcmp(b, "\0PBP", 4) == 0) return "it's a PBP package, not an EBOOT.BIN";
    if (n >= 2 && b[0] == 0x1F && b[1] == 0x8B) return "it's gzip-compressed";
    return "it isn't a decrypted PSP program";
}

typedef struct { library *lib; library_file_cb cb; void *user; int depth, in_disc; } scan_ctx;

static void scan_dir(const char *dir, scan_ctx *s);

typedef struct { const char *dir; scan_ctx *s; } dir_ctx;

static void scan_dump(const char *path, scan_ctx *s)
{
    psp_disc d;
    char err[160], note[256];
    const rw_version *ver = NULL;
    bool d_ok;
    s->lib->dumps++;
    if ((d_ok = psp_disc_open(&d, path, err, sizeof err))) {
        ver = d.ver;
        if (d.ver) snprintf(note, sizeof note, "%s%s, %s (recognised)", d.kind == DUMP_FOLDER ? "disc folder of " : "", d.ver->name, d.build->name);
        else if (d.same_id) snprintf(note, sizeof note, "%s %s: an unknown build of %s (EBOOT.BIN %s)", d.disc_id, d.disc_version, d.same_id->name, d.eboot_sha1);
        else snprintf(note, sizeof note, "%s %s \"%s\": not Final Fantasy IV: The Complete Collection", d.disc_id, d.disc_version, d.title);
        psp_disc_close(&d);
    } else {
        snprintf(note, sizeof note, "%s", err);
    }
    if (!ver) {
        char why[112];
        if (d_ok && d.same_id) {
            snprintf(why, sizeof why, "it's a modified or unknown build of %s", d.same_id->name);
            stray_dump(s->lib, path, 3, why);
        } else if (d_ok) {
            snprintf(why, sizeof why, "it's another game (%s)", d.disc_id);
            stray_dump(s->lib, path, 2, why);
        } else {
            snprintf(why, sizeof why, "it can't be read (%.60s)", err);
            stray_dump(s->lib, path, 1, why);
        }
    }
    if (ver) {
        library_version *v = slot(s->lib, ver);
        bool folder = fs_is_dir(path);
        /* an image is verified as a whole, so it wins over a folder of the same version */
        if (v && (!v->dump[0] || (v->dump_is_folder && !folder))) {
            snprintf(v->dump, sizeof v->dump, "%s", path);
            v->dump_is_folder = folder;
        }
    }
    if (s->cb) s->cb(path, false, ver, note, s->user);
}

static bool scan_one(const char *name, bool is_dir, void *user)
{
    dir_ctx *c = user;
    scan_ctx *s = c->s;
    char path[RW_PATH_MAX], note[256];
    const rw_version *ver = NULL;
    if (!fs_join(path, c->dir, name)) return true;
    if (is_dir) {
        /* a folder of the disc's files is a dump; look inside too, for the decrypted EBOOT.BIN
           a decryption tool writes there */
        bool disc = disc_folder_sniff(path);
        if (disc) scan_dump(path, s);
        if (s->depth < 8) {
            s->depth++;
            s->in_disc += disc;
            scan_dir(path, s);
            s->in_disc -= disc;
            s->depth--;
        }
        return true;
    }
    if (fs_has_ext(name, ".iso") || fs_has_ext(name, ".chd")) {
        scan_dump(path, s);
    } else if (psp_elf_sniff(path)) {
        s->lib->elfs++;
        const char *why;
        ver = library_identify_elf_why(path, note, sizeof note, &why);
        if (ver) {
            library_version *v = slot(s->lib, ver);
            if (v && !v->elf[0]) snprintf(v->elf, sizeof v->elf, "%s", path);
        } else if (why) {
            /* the game's own program decrypted wrongly is the closest miss; another program the farthest */
            stray(s->lib, path, strstr(why, "decryption") ? 5 : 3, why);
        }
        if (s->cb) s->cb(path, true, ver, note, s->user);
    } else if (!s->in_disc) {
        /* the disc's own encrypted EBOOT.BIN and other .BIN files in a folder of the disc's files are expected */
        const char *odd;
        if (psp_container_sniff(path)) {
            stray(s->lib, path, 4, "it's still encrypted");
            if (s->cb) s->cb(path, true, NULL, "an encrypted EBOOT.BIN (~PSP): Red Wings needs it decrypted", s->user);
        } else if ((odd = odd_program(path)) != NULL) {
            stray(s->lib, path, 2, odd);
            if (s->cb) s->cb(path, true, NULL, odd, s->user);
        }
    }
    return true;
}

static void scan_dir(const char *dir, scan_ctx *s)
{
    dir_ctx c = {dir, s};
    fs_list_dir(dir, scan_one, &c);
}

void library_scan(library *lib, const char *dir, library_file_cb cb, void *user)
{
    scan_ctx s = {lib, cb, user, 0, 0};
    memset(lib, 0, sizeof *lib);
    if (fs_is_dir(dir)) scan_dir(dir, &s);
}

const library_version *library_find(const library *lib, const rw_version *ver)
{
    for (int i = 0; i < lib->n; i++)
        if (lib->v[i].ver == ver) return &lib->v[i];
    return NULL;
}

bool library_ready(const library_version *v)
{
    return v && v->dump[0] && v->elf[0];
}
