#include "formats/psp_disc.h"

#include "core/fs.h"
#include "core/log.h"
#include "crypto/sha1.h"
#include "formats/chd.h"
#include "formats/disc_folder.h"
#include "formats/sfo.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHUNK (1u << 20)

static void set_err(char *err, size_t cap, const char *msg)
{
    if (err && cap) snprintf(err, cap, "%s", msg);
}

bool psp_disc_sniff(const char *path, dump_kind *kind)
{
    uint8_t b[8];
    FILE *f;
    bool ok = false;
    if (fs_is_dir(path)) {
        if (!disc_folder_sniff(path)) return false;
        *kind = DUMP_FOLDER;
        return true;
    }
    f = fs_open(path, "rb");
    if (!f) return false;
    if (fread(b, 1, 8, f) == 8 && memcmp(b, "MComprHD", 8) == 0) {
        *kind = DUMP_CHD;
        ok = true;
    } else if (fs_seek(f, 16 * ISO_BLOCK + 1) && fread(b, 1, 5, f) == 5 && memcmp(b, "CD001", 5) == 0) {
        *kind = DUMP_ISO;
        ok = true;
    }
    fclose(f);
    return ok;
}

static bool hash_storage(storage *s, uint8_t out[20])
{
    sha1_ctx c;
    uint8_t *buf = malloc(CHUNK);
    uint64_t off = 0;
    if (!buf) return false;
    sha1_init(&c);
    while (off < s->size) {
        size_t n = s->size - off < CHUNK ? (size_t)(s->size - off) : CHUNK;
        if (!storage_read(s, off, buf, n)) { free(buf); return false; }
        sha1_update(&c, buf, n);
        off += n;
    }
    free(buf);
    sha1_final(&c, out);
    return true;
}

static bool hash_entry(const iso_fs *fs, const iso_entry *e, char hex[41])
{
    uint8_t dg[20];
    storage *s = iso_file(fs, e);
    bool ok = s && hash_storage(s, dg);
    storage_close(s);
    if (ok) sha1_hex(dg, hex);
    return ok;
}

/* A disc folder holding the decrypted ELF: its EBOOT.BIN no longer tells the builds apart, so
   PARAM.SFO does (it differs between the UMD and the PSN download). */
static const rw_build *pick_build(psp_disc *d)
{
    iso_entry e;
    char hex[41];
    if (d->ver->nbuilds == 0) return NULL;
    if (iso_find(&d->fs, "PSP_GAME/PARAM.SFO", &e) && hash_entry(&d->fs, &e, hex))
        for (int b = 0; b < d->ver->nbuilds; b++)
            for (int i = 0; i < d->ver->builds[b].nfiles; i++)
                if (strcmp(d->ver->builds[b].files[i].path, "PSP_GAME/PARAM.SFO") == 0 &&
                    strcmp(d->ver->builds[b].files[i].sha1, hex) == 0)
                    return &d->ver->builds[b];
    return &d->ver->builds[0];
}

bool psp_disc_open(psp_disc *d, const char *path, char *err, size_t cap)
{
    uint8_t *buf;
    size_t n;
    sfo s;
    iso_entry eb;
    memset(d, 0, sizeof *d);
    if (!psp_disc_sniff(path, &d->kind)) { set_err(err, cap, "not an ISO 9660 image, a CHD or a disc folder"); return false; }
    if (d->kind == DUMP_FOLDER) {
        d->image = disc_folder_open(path, NULL, 0, err, cap);
        if (!d->image) return false;
    } else if (!(d->file = storage_open_file(path))) {
        set_err(err, cap, "cannot open the file");
        return false;
    } else if (d->kind == DUMP_CHD) {
        d->image = chd_open_image(d->file, err, cap);
        if (!d->image) { psp_disc_close(d); return false; }
        chd_describe(d->image, d->chd_info, sizeof d->chd_info);
    } else {
        d->image = d->file;
    }
    if (!iso_open(&d->fs, d->image)) {
        set_err(err, cap, d->kind == DUMP_CHD ? "the CHD holds no readable ISO 9660 image (damaged, or an unsupported codec: see the log)" : "damaged ISO 9660 image");
        psp_disc_close(d);
        return false;
    }

    buf = iso_read_file(&d->fs, "UMD_DATA.BIN", 4096, &n);
    if (buf) {
        size_t i = 0;
        while (i < n && i < sizeof d->umd_data - 1 && buf[i] != '|' && buf[i] >= 0x20 && buf[i] < 0x7f) {
            d->umd_data[i] = (char)buf[i];
            i++;
        }
        free(buf);
    }
    buf = iso_read_file(&d->fs, "PSP_GAME/PARAM.SFO", 64 * 1024, &n);
    if (!buf || !sfo_parse(&s, buf, n)) {
        free(buf);
        set_err(err, cap, "not a PSP game (no readable PSP_GAME/PARAM.SFO)");
        psp_disc_close(d);
        return false;
    }
    free(buf);
    snprintf(d->disc_id, sizeof d->disc_id, "%s", sfo_str(&s, "DISC_ID") ? sfo_str(&s, "DISC_ID") : "");
    snprintf(d->disc_version, sizeof d->disc_version, "%s", sfo_str(&s, "DISC_VERSION") ? sfo_str(&s, "DISC_VERSION") : "");
    snprintf(d->title, sizeof d->title, "%s", sfo_str(&s, "TITLE") ? sfo_str(&s, "TITLE") : "");
    d->same_id = versions_by_disc_id(d->disc_id);

    if (!iso_find(&d->fs, "PSP_GAME/SYSDIR/EBOOT.BIN", &eb) || eb.is_dir) {
        set_err(err, cap, "no PSP_GAME/SYSDIR/EBOOT.BIN");
        psp_disc_close(d);
        return false;
    }
    if (!hash_entry(&d->fs, &eb, d->eboot_sha1)) {
        set_err(err, cap, "EBOOT.BIN cannot be read (damaged or cut short)");
        psp_disc_close(d);
        return false;
    }
    d->eboot_size = eb.size;
    {
        uint8_t h[0x30];
        if (eb.size >= sizeof h && storage_read(d->image, (uint64_t)eb.lba * ISO_BLOCK, h, sizeof h) && memcmp(h, "~PSP", 4) == 0)
            d->eboot_elf_size = (uint32_t)h[0x28] | (uint32_t)h[0x29] << 8 | (uint32_t)h[0x2A] << 16 | (uint32_t)h[0x2B] << 24;
    }
    d->ver = versions_by_eboot(d->eboot_sha1, &d->build);
    if (!d->ver && d->kind == DUMP_FOLDER && (d->ver = versions_by_elf(d->eboot_sha1)) != NULL) {
        d->eboot_decrypted = true;   /* the decrypted ELF in EBOOT.BIN's place */
        d->eboot_elf_size = eb.size;
        d->build = pick_build(d);
    }
    if (d->ver && !d->build) d->ver = NULL;   /* a decrypted ELF of a version no disc was seen of */
    if (d->ver && d->kind == DUMP_FOLDER) {
        /* again, with every file at its sector on the real disc: the game finds raw sectors
           through the file system (sce_lbn) and must see the same layout */
        storage *again = disc_folder_open(path, d->build->files, d->build->nfiles, err, cap);
        if (!again) { psp_disc_close(d); return false; }
        storage_close(d->image);
        d->image = again;
        if (!iso_open(&d->fs, d->image)) { set_err(err, cap, "the disc folder can't be laid out"); psp_disc_close(d); return false; }
    }
    LOGI(SUB_FILES, "dump %s: %s %s, EBOOT.BIN %s -> %s %s", path, d->disc_id, d->disc_version, d->eboot_sha1,
         d->ver ? d->ver->id : "not recognised", d->build ? d->build->name : "");
    return true;
}

void psp_disc_read_ahead(psp_disc *d)
{
    storage *ahead = storage_ahead(d->image);
    if (!ahead) return;
    if (d->file == d->image) d->file = ahead;   /* an ISO: the same storage, closed once */
    d->image = ahead;
    d->fs.s = ahead;
}

void psp_disc_close(psp_disc *d)
{
    if (d->image && d->image != d->file) storage_close(d->image);
    storage_close(d->file);
    d->image = d->file = NULL;
}

static bool same_path(const char *a, const char *b)
{
    for (; *a && *b; a++, b++)
        if (toupper((unsigned char)*a) != toupper((unsigned char)*b)) return false;
    return *a == *b;
}

typedef struct {
    psp_disc *d;
    psp_verify_cb cb;
    void *user;
    psp_verify_result *r;
    bool *seen;
    bool ok;
} verify_ctx;

static bool verify_file(const char *path, const iso_entry *e, void *user)
{
    verify_ctx *v = user;
    const rw_version *ver = v->d->ver;
    const rw_build *bd = v->d->build;
    char hex[41];
    int i;
    v->r->files++;
    for (i = 0; i < bd->nfiles; i++)
        if (same_path(bd->files[i].path, path)) break;
    if (i == bd->nfiles) {
        v->r->extra++;
        if (v->cb) v->cb(path, "extra", v->user);
        return true;
    }
    v->seen[i] = true;
    if (!hash_entry(&v->d->fs, e, hex)) { v->ok = false; return false; }
    if (v->d->eboot_decrypted && same_path(path, "PSP_GAME/SYSDIR/EBOOT.BIN") && strcmp(hex, ver->elf_sha1) == 0) {
        v->r->ok++;   /* the decrypted ELF in place of the original: as good as the original */
        if (v->cb) v->cb(path, "ok (decrypted)", v->user);
        return true;
    }
    if (e->size == bd->files[i].size && strcmp(hex, bd->files[i].sha1) == 0) {
        v->r->ok++;
        if (v->cb) v->cb(path, "ok", v->user);
    } else {
        v->r->differs++;
        if (v->cb) v->cb(path, "differs", v->user);
    }
    return true;
}

bool psp_disc_verify(psp_disc *d, psp_verify_cb cb, void *user, psp_verify_result *r)
{
    verify_ctx v;
    memset(r, 0, sizeof *r);
    if (!d->ver) return false;
    v.d = d; v.cb = cb; v.user = user; v.r = r; v.ok = true;
    v.seen = calloc((size_t)d->build->nfiles + 1, sizeof *v.seen);
    if (!v.seen) return false;
    if (!iso_walk(&d->fs, verify_file, &v)) v.ok = false;
    for (int i = 0; v.ok && i < d->build->nfiles; i++)
        if (!v.seen[i]) {
            r->missing++;
            if (cb) cb(d->build->files[i].path, "missing", user);
        }
    free(v.seen);
    if (v.ok && d->build->image_sha1 && d->kind != DUMP_FOLDER) {   /* a made-up image has no recorded hash */
        uint8_t dg[20];
        r->image_known = true;
        if (!hash_storage(d->image, dg)) return false;
        sha1_hex(dg, r->image_sha1);
        r->image_match = strcmp(r->image_sha1, d->build->image_sha1) == 0;
    }
    return v.ok;
}

typedef struct { psp_disc *d; const char *out; psp_extract_cb cb; void *user; bool ok; } extract_ctx;

static bool starts_with(const char *s, const char *prefix)
{
    for (; *prefix; s++, prefix++)
        if (toupper((unsigned char)*s) != toupper((unsigned char)*prefix)) return false;
    return true;
}

static bool extract_file(const char *path, const iso_entry *e, void *user)
{
    extract_ctx *x = user;
    char rel[512], full[RW_PATH_MAX], dir[RW_PATH_MAX];
    storage *s;
    FILE *f;
    uint8_t *buf;
    uint64_t off = 0;
    /* Not needed to play: the disc's firmware updater, and the encrypted copy of USRDIR's data
       that the optional Memory Stick install uses. */
    if (starts_with(path, "PSP_GAME/SYSDIR/UPDATE/") || starts_with(path, "PSP_GAME/INSDIR/")) return true;
    snprintf(rel, sizeof rel, "%s", path);
    for (char *p = rel; *p; p++)
        if (*p == '/') *p = RW_PATH_SEP;
    if (strstr(rel, "..") || !fs_join(full, x->out, rel) || !fs_dirname(dir, full) || !fs_mkdirs(dir)) {
        x->ok = false;
        return false;
    }
    if (x->cb) x->cb(path, e->size, x->user);
    s = iso_file(&x->d->fs, e);
    f = fs_open(full, "wb");
    buf = malloc(CHUNK);
    if (!s || !f || !buf) x->ok = false;
    while (x->ok && off < e->size) {
        size_t n = e->size - off < CHUNK ? (size_t)(e->size - off) : CHUNK;
        if (!storage_read(s, off, buf, n) || fwrite(buf, 1, n, f) != n) x->ok = false;
        off += n;
    }
    free(buf);
    if (f && fclose(f) != 0) x->ok = false;
    storage_close(s);
    if (!x->ok) LOGE(SUB_FILES, "extract: cannot write %s", full);
    return x->ok;
}

bool psp_disc_extract(psp_disc *d, const char *out_dir, psp_extract_cb cb, void *user)
{
    extract_ctx x = {d, out_dir, cb, user, true};
    if (!fs_mkdirs(out_dir)) return false;
    return iso_walk(&d->fs, extract_file, &x) && x.ok;
}

typedef struct { psp_disc *d; psp_manifest_cb cb; void *user; bool ok; } manifest_ctx;

static bool manifest_file(const char *path, const iso_entry *e, void *user)
{
    manifest_ctx *m = user;
    char hex[41];
    if (!hash_entry(&m->d->fs, e, hex)) { m->ok = false; return false; }
    m->cb(path, e->size, e->lba, hex, m->user);
    return true;
}

bool psp_disc_manifest(psp_disc *d, psp_manifest_cb cb, void *user)
{
    manifest_ctx m = {d, cb, user, true};
    return iso_walk(&d->fs, manifest_file, &m) && m.ok;
}
