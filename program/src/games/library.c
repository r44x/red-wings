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

const rw_version *library_identify_elf(const char *path, char *note, size_t cap)
{
    psp_elf_info info;
    char err[128];
    const rw_version *ver;
    if (!psp_elf_identify(path, &info, err, sizeof err)) {
        snprintf(note, cap, "ELF, %s", err);
        return NULL;
    }
    ver = versions_by_elf(info.sha1);
    if (ver) {
        snprintf(note, cap, "decrypted EBOOT.BIN of %s (recognised)", ver->name);
    } else if ((ver = versions_by_elf_size(info.size)) != NULL) {
        snprintf(note, cap, "the size of %s's decrypted EBOOT.BIN, but different content (SHA-1 %s): a bad decryption?",
                 ver->name, info.sha1);
        ver = NULL;
    } else {
        snprintf(note, cap, "ELF \"%s\", not a known decrypted EBOOT.BIN (%u bytes, SHA-1 %s)", info.module_name,
                 (unsigned)info.size, info.sha1);
    }
    return ver;
}

typedef struct { library *lib; library_file_cb cb; void *user; int depth; } scan_ctx;

static void scan_dir(const char *dir, scan_ctx *s);

typedef struct { const char *dir; scan_ctx *s; } dir_ctx;

static void scan_dump(const char *path, scan_ctx *s)
{
    psp_disc d;
    char err[160], note[256];
    const rw_version *ver = NULL;
    s->lib->dumps++;
    if (psp_disc_open(&d, path, err, sizeof err)) {
        ver = d.ver;
        if (d.ver) snprintf(note, sizeof note, "%s%s, %s (recognised)", d.kind == DUMP_FOLDER ? "disc folder of " : "", d.ver->name, d.build->name);
        else if (d.same_id) snprintf(note, sizeof note, "%s %s: an unknown build of %s (EBOOT.BIN %s)", d.disc_id, d.disc_version, d.same_id->name, d.eboot_sha1);
        else snprintf(note, sizeof note, "%s %s \"%s\": not Final Fantasy IV: The Complete Collection", d.disc_id, d.disc_version, d.title);
        psp_disc_close(&d);
    } else {
        snprintf(note, sizeof note, "%s", err);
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
        if (disc_folder_sniff(path)) scan_dump(path, s);
        if (s->depth < 8) { s->depth++; scan_dir(path, s); s->depth--; }
        return true;
    }
    if (fs_has_ext(name, ".iso") || fs_has_ext(name, ".chd")) {
        scan_dump(path, s);
    } else if (psp_elf_sniff(path)) {
        s->lib->elfs++;
        ver = library_identify_elf(path, note, sizeof note);
        if (ver) {
            library_version *v = slot(s->lib, ver);
            if (v && !v->elf[0]) snprintf(v->elf, sizeof v->elf, "%s", path);
        }
        if (s->cb) s->cb(path, true, ver, note, s->user);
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
    scan_ctx s = {lib, cb, user, 0};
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
