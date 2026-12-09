/* IoFileMgrForUser and sceUmdUser. Devices: disc0: / umd0: / umd1: read the disc image in place
   (ISO 9660), ms0: is a host folder (saves). Parameters and structures from the public SDK
   documentation (pspiofilemgr.h, pspiofilemgr_stat.h, pspiofilemgr_dirent.h, pspumd.h).
   Asynchronous calls complete at once; their wait returns the result. */
#include "machine/hle.h"

#include "core/fs.h"
#include "core/thread.h"
#include "formats/iso9660.h"

#include <stdio.h>
#include <stdlib.h>

#define FD_FIRST 3

typedef struct { char name[128]; uint32_t size; bool is_dir; } io_dirent;

enum { DEV_DISC = 0, DEV_MS = 1, DEV_NONE = -1 };

/* "disc0:/PSP_GAME/USRDIR/x" -> DEV_DISC, "/PSP_GAME/USRDIR/x"; "ms0:/PSP/SAVEDATA" -> DEV_MS, host path */
static int resolve(const psp *p, const char *path, char *out, size_t cap)
{
    const char *colon = strchr(path, ':'), *rest;
    size_t dl;
    if (!colon) return DEV_NONE;
    dl = (size_t)(colon - path);
    rest = colon + 1;
    if ((dl == 5 && (strncmp(path, "disc0", 5) == 0)) || (dl == 4 && (strncmp(path, "umd0", 4) == 0 || strncmp(path, "umd1", 4) == 0))) {
        snprintf(out, cap, "%s%s", rest[0] == '/' ? "" : "/", rest);
        return p->have_disc ? DEV_DISC : DEV_NONE;
    }
    if ((dl == 3 && strncmp(path, "ms0", 3) == 0) || (dl == 6 && strncmp(path, "fatms0", 6) == 0)) {
        if (!p->ms_root[0]) return DEV_NONE;
        snprintf(out, cap, "%s/%s", p->ms_root, rest[0] == '/' ? rest + 1 : rest);
        return DEV_MS;
    }
    return DEV_NONE;
}

uint8_t *io_read_disc_file(psp *p, const char *path, size_t *size)
{
    char where[600];
    iso_entry e;
    if (resolve(p, path, where, sizeof where) != DEV_DISC || !iso_find(&p->disc.fs, where, &e) || e.is_dir)
        return NULL;
    uint8_t *b = malloc(e.size ? e.size : 1);
    if (!b) return NULL;
    if (!storage_read(p->disc.image, (uint64_t)e.lba * ISO_BLOCK, b, e.size)) {
        free(b);
        return NULL;
    }
    *size = e.size;
    return b;
}

static k_file *file_of(psp *p, uint32_t fd)
{
    if (fd < FD_FIRST || fd >= K_MAX_FILES || !p->files[fd].used) return NULL;
    return &p->files[fd];
}

static void free_file(k_file *f)
{
    if (f->host) fclose(f->host);
    free(f->dir);
    memset(f, 0, sizeof *f);
}

void io_close_all(psp *p)
{
    for (int i = 0; i < K_MAX_FILES; i++) if (p->files[i].used) free_file(&p->files[i]);
}

static int32_t do_open(psp *p, const char *path, uint32_t flags)
{
    char where[600];
    int dev = resolve(p, path, where, sizeof where), fd = -1;
    k_file *f;
    for (int i = FD_FIRST; i < K_MAX_FILES; i++) if (!p->files[i].used) { fd = i; break; }
    if (fd < 0) return (int32_t)IO_EMFILE;
    f = &p->files[fd];
    if (dev == DEV_DISC) {
        iso_entry e;
        if (flags & 0x0002u) return (int32_t)0x8001001Eu;   /* EROFS: writing to the disc */
        long lbn, size;
        int used = 0;
        /* "/sce_lbn0x<sector>_size0x<bytes>": raw sectors, as the game opens a file found inside
           its own archives (seen at +0F9D38 with sce_lbn0x2069e_size0x7bd66) */
        if (sscanf(where, "/sce_lbn%li_size%li%n", &lbn, &size, &used) == 2 && where[used] == 0) {
            memset(f, 0, sizeof *f);
            f->lba = (uint32_t)lbn;
            f->size = (uint32_t)size;
        } else {
            if (!iso_find(&p->disc.fs, where, &e) || e.is_dir) return (int32_t)IO_ENOENT;
            memset(f, 0, sizeof *f);
            f->lba = e.lba;
            f->size = e.size;
        }
    } else if (dev == DEV_MS) {
        const char *mode = (flags & 0x0002u) ? ((flags & 0x0400u) ? "w+b" : (flags & 0x0200u) && !fs_is_file(where) ? "w+b" : "r+b") : "rb";
        FILE *h;
        if ((flags & 0x0800u) && fs_is_file(where)) return (int32_t)0x80010011u;   /* EEXIST */
        h = fs_open(where, mode);
        if (!h) return (int32_t)IO_ENOENT;
        memset(f, 0, sizeof *f);
        f->host = h;
        if (flags & 0x0100u) fs_seek(h, fs_size(where));
        f->dev = DEV_MS;
    } else {
        return (int32_t)IO_ENOENT;
    }
    f->used = true;
    f->dev = dev;
    snprintf(f->path, sizeof f->path, "%s", path);
    return fd;
}

static void io_open(psp *p)
{
    char path[160];
    int32_t r;
    psp_str(p, ARG(0), path, sizeof path);
    r = do_open(p, path, ARG(1));
    LOGD(SUB_FILES, "sceIoOpen(\"%s\", 0x%X) -> 0x%08X", path, ARG(1), (uint32_t)r);
    hle_ret(p, (uint32_t)r);
}

static void io_open_async(psp *p)
{
    char path[160];
    int32_t r;
    psp_str(p, ARG(0), path, sizeof path);
    r = do_open(p, path, ARG(1));
    LOGD(SUB_FILES, "sceIoOpenAsync(\"%s\", 0x%X) -> 0x%08X", path, ARG(1), (uint32_t)r);
    if (r >= 0) { p->files[r].async_result = r; p->files[r].async_pending = true; }
    hle_ret(p, (uint32_t)r);
}

static void io_close(psp *p)
{
    k_file *f = file_of(p, ARG(0));
    if (ARG(0) < FD_FIRST) { hle_ret(p, 0); return; }
    if (!f) { hle_ret(p, IO_EBADF); return; }
    free_file(f);
    hle_ret(p, 0);
}

static void io_close_async(psp *p)
{
    k_file *f = file_of(p, ARG(0));
    if (!f) { hle_ret(p, IO_EBADF); return; }
    f->closing = true;
    f->async_result = 0;
    f->async_pending = true;
    hle_ret(p, 0);
}

static int64_t do_read(psp *p, k_file *f, uint32_t buf, uint32_t size)
{
    uint8_t *dst;
    if (f->is_dir) return (int64_t)(int32_t)IO_EBADF;
    if (f->dev == DEV_MS) {
        dst = psp_ptr(p, buf, size);
        if (!dst) return (int64_t)(int32_t)IO_EINVAL;
        return (int64_t)fread(dst, 1, size, f->host);
    }
    if (f->pos >= f->size) return 0;
    if (size > f->size - f->pos) size = (uint32_t)(f->size - f->pos);
    dst = psp_ptr(p, buf, size);
    if (!dst) { psp_stop(p, "sceIoRead of %s into 0x%08X+0x%X: outside memory", f->path, buf, size); return -1; }
    {
        uint64_t t0 = p->slow_ns ? rw_now_ns() : 0;
        if (!storage_read(p->disc.image, (uint64_t)f->lba * ISO_BLOCK + f->pos, dst, size)) {
            psp_stop(p, "can't read %s at 0x%llX from the disc image", f->path, (unsigned long long)f->pos);
            return -1;
        }
        if (t0) { p->prof_io_ns += rw_now_ns() - t0; p->prof_io_bytes += size; }
    }
    f->pos += size;
    return size;
}

static void io_read(psp *p)
{
    k_file *f = file_of(p, ARG(0));
    if (!f) { hle_ret(p, IO_EBADF); return; }
    hle_ret(p, (uint32_t)do_read(p, f, ARG(1), ARG(2)));
}

static void io_read_async(psp *p)
{
    k_file *f = file_of(p, ARG(0));
    if (!f) { hle_ret(p, IO_EBADF); return; }
    f->async_result = (int32_t)do_read(p, f, ARG(1), ARG(2));
    f->async_pending = true;
    hle_ret(p, 0);
}

static int64_t do_write(psp *p, uint32_t fd, uint32_t buf, uint32_t size)
{
    k_file *f;
    const uint8_t *src = psp_ptr(p, buf, size);
    if (fd == 1 || fd == 2) {
        char line[256];
        size_t n = size < sizeof line - 1 ? size : sizeof line - 1;
        if (src) { memcpy(line, src, n); line[n] = 0; while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0; LOGI(SUB_MACHINE, "game: %s", line); }
        return size;
    }
    f = file_of(p, fd);
    if (!f) return (int64_t)(int32_t)IO_EBADF;
    if (f->dev != DEV_MS || !src) return (int64_t)(int32_t)0x8001001Eu;
    return (int64_t)fwrite(src, 1, size, f->host);
}

static void io_write(psp *p) { hle_ret(p, (uint32_t)do_write(p, ARG(0), ARG(1), ARG(2))); }

static void io_write_async(psp *p)
{
    k_file *f = file_of(p, ARG(0));
    if (!f) { hle_ret(p, IO_EBADF); return; }
    f->async_result = (int32_t)do_write(p, ARG(0), ARG(1), ARG(2));
    f->async_pending = true;
    hle_ret(p, 0);
}

/* (fd, unused, offset low a2 / high a3, whence t0): the 64-bit offset is aligned to a register pair */
static int64_t do_seek(psp *p, k_file *f, int64_t off, uint32_t whence)
{
    int64_t base = whence == 1 ? (int64_t)f->pos : whence == 2 ? (int64_t)(f->dev == DEV_MS ? 0 : f->size) : 0;
    (void)p;
    if (f->dev == DEV_MS) {
        int w = whence == 1 ? SEEK_CUR : whence == 2 ? SEEK_END : SEEK_SET;
        if (fseek(f->host, (long)off, w) != 0) return (int64_t)(int32_t)IO_EINVAL;
        return (int64_t)ftell(f->host);
    }
    if (base + off < 0) return (int64_t)(int32_t)IO_EINVAL;
    f->pos = (uint64_t)(base + off);
    return (int64_t)f->pos;
}

static void io_lseek(psp *p)
{
    k_file *f = file_of(p, ARG(0));
    int64_t off = (int64_t)((uint64_t)ARG(3) << 32 | ARG(2));
    if (!f) { hle_ret64(p, (uint64_t)(int64_t)(int32_t)IO_EBADF); return; }
    hle_ret64(p, (uint64_t)do_seek(p, f, off, ARG(4)));
}

static void io_lseek_async(psp *p)
{
    k_file *f = file_of(p, ARG(0));
    int64_t off = (int64_t)((uint64_t)ARG(3) << 32 | ARG(2));
    if (!f) { hle_ret(p, IO_EBADF); return; }
    f->async_result = (int32_t)do_seek(p, f, off, ARG(4));
    f->async_pending = true;
    hle_ret(p, 0);
}

static void async_done(psp *p, bool poll)
{
    k_file *f = file_of(p, ARG(0));
    if (!f) { hle_ret(p, IO_EBADF); return; }
    if (!f->async_pending) { hle_ret(p, poll ? 1u : 0x80020329u); return; }   /* nothing pending */
    psp_w32(p, ARG(1), (uint32_t)f->async_result);
    psp_w32(p, ARG(1) + 4, f->async_result < 0 ? 0xFFFFFFFFu : 0);
    f->async_pending = false;
    if (f->closing) free_file(f);
    hle_ret(p, 0);
}
static void io_wait_async_cb(psp *p) { k_run_callbacks(p); async_done(p, false); }
static void io_poll_async(psp *p) { async_done(p, true); }

/* SceIoStat: mode, attr, size (64-bit at 8), three ScePspDateTime (16 bytes each), private */
static void fill_stat(psp *p, uint32_t a, bool is_dir, uint64_t size)
{
    uint8_t *b = psp_ptr(p, a, 0x58);
    if (!b) return;
    memset(b, 0, 0x58);
    psp_w32(p, a, is_dir ? 0x11FFu : 0x21FFu);
    psp_w32(p, a + 4, is_dir ? 0x10u : 0x20u);
    psp_w32(p, a + 8, (uint32_t)size);
    psp_w32(p, a + 12, (uint32_t)(size >> 32));
    for (int k = 0; k < 3; k++) {   /* 2026-01-01 00:00 */
        psp_w16(p, a + 16 + 16 * (uint32_t)k, 2026);
        psp_w16(p, a + 18 + 16 * (uint32_t)k, 1);
        psp_w16(p, a + 20 + 16 * (uint32_t)k, 1);
    }
}

static void io_getstat(psp *p)
{
    char path[160], where[600];
    int dev;
    psp_str(p, ARG(0), path, sizeof path);
    dev = resolve(p, path, where, sizeof where);
    if (dev == DEV_DISC) {
        iso_entry e;
        if (!iso_find(&p->disc.fs, where, &e)) { hle_ret(p, IO_ENOENT); return; }
        fill_stat(p, ARG(1), e.is_dir, e.size);
        hle_ret(p, 0);
    } else if (dev == DEV_MS && (fs_is_file(where) || fs_is_dir(where))) {
        fill_stat(p, ARG(1), fs_is_dir(where), fs_is_file(where) ? (uint64_t)fs_size(where) : 0);
        hle_ret(p, 0);
    } else {
        hle_ret(p, IO_ENOENT);
    }
    LOGD(SUB_FILES, "sceIoGetstat(\"%s\") -> 0x%08X", path, p->cpu->r[2]);
}

typedef struct { io_dirent *e; int n, cap; const char *base; } listing;

static bool add_ent(listing *l, const char *name, uint32_t size, bool is_dir)
{
    if (l->n == l->cap) {
        int cap = l->cap ? l->cap * 2 : 16;
        io_dirent *e = realloc(l->e, (size_t)cap * sizeof *e);
        if (!e) return false;
        l->e = e;
        l->cap = cap;
    }
    snprintf(l->e[l->n].name, sizeof l->e[l->n].name, "%s", name);
    l->e[l->n].size = size;
    l->e[l->n].is_dir = is_dir;
    l->n++;
    return true;
}

static bool iso_ent(const iso_entry *e, void *user) { return add_ent(user, e->name, e->size, e->is_dir); }

static bool host_ent(const char *name, bool is_dir, void *user)
{
    listing *l = user;
    char full[700];
    fs_join(full, l->base, name);
    return add_ent(l, name, is_dir ? 0 : (uint32_t)fs_size(full), is_dir);
}

static void io_dopen(psp *p)
{
    char path[160], where[600];
    int dev, fd = -1;
    listing l = {0};
    psp_str(p, ARG(0), path, sizeof path);
    dev = resolve(p, path, where, sizeof where);
    for (int i = FD_FIRST; i < K_MAX_FILES; i++) if (!p->files[i].used) { fd = i; break; }
    if (fd < 0) { hle_ret(p, IO_EMFILE); return; }
    add_ent(&l, ".", 0, true);
    add_ent(&l, "..", 0, true);
    if (dev == DEV_DISC) {
        iso_entry e;
        if (!iso_find(&p->disc.fs, where, &e) || !e.is_dir) { free(l.e); hle_ret(p, IO_ENOENT); return; }
        iso_list(&p->disc.fs, &e, iso_ent, &l);
    } else if (dev == DEV_MS && fs_is_dir(where)) {
        l.base = where;
        fs_list_dir(where, host_ent, &l);
    } else {
        free(l.e);
        LOGD(SUB_FILES, "sceIoDopen(\"%s\") -> not found", path);
        hle_ret(p, IO_ENOENT);
        return;
    }
    memset(&p->files[fd], 0, sizeof p->files[fd]);
    p->files[fd].used = true;
    p->files[fd].is_dir = true;
    p->files[fd].dir = l.e;
    p->files[fd].dir_count = l.n;
    snprintf(p->files[fd].path, sizeof p->files[fd].path, "%s", path);
    hle_ret(p, (uint32_t)fd);
}

static void io_dread(psp *p)
{
    k_file *f = file_of(p, ARG(0));
    const io_dirent *e;
    if (!f || !f->is_dir) { hle_ret(p, IO_EBADF); return; }
    if (f->dir_index >= f->dir_count) { hle_ret(p, 0); return; }
    e = &((const io_dirent *)f->dir)[f->dir_index++];
    fill_stat(p, ARG(1), e->is_dir, e->size);
    {
        uint8_t *name = psp_ptr(p, ARG(1) + 0x58, 256);
        if (name) { memset(name, 0, 256); memcpy(name, e->name, strlen(e->name)); }
    }
    hle_ret(p, 1);
}

static void io_dclose(psp *p) { io_close(p); }

static void io_mkdir(psp *p)
{
    char path[160], where[600];
    psp_str(p, ARG(0), path, sizeof path);
    if (resolve(p, path, where, sizeof where) != DEV_MS) { hle_ret(p, 0x8001001Eu); return; }
    if (fs_is_dir(where)) { hle_ret(p, 0x80010011u); return; }
    hle_ret(p, fs_mkdirs(where) ? 0 : IO_ENOENT);
}

static void io_rename(psp *p)
{
    char a[160], b[160], wa[600], wb[600];
    psp_str(p, ARG(0), a, sizeof a);
    psp_str(p, ARG(1), b, sizeof b);
    if (!strchr(b, ':')) {   /* the new name may be relative to the old one's folder */
        char dir[160];
        const char *slash = strrchr(a, '/');
        snprintf(dir, sizeof dir, "%.*s", slash ? (int)(slash - a) : 0, a);
        snprintf(b, sizeof b, "%s/%s", dir, (const char *)psp_ptr(p, ARG(1), 1));
    }
    if (resolve(p, a, wa, sizeof wa) != DEV_MS || resolve(p, b, wb, sizeof wb) != DEV_MS) { hle_ret(p, 0x8001001Eu); return; }
    hle_ret(p, fs_rename(wa, wb) ? 0 : IO_ENOENT);
}

static void io_sync(psp *p) { hle_ret(p, 0); }

static void io_devctl(psp *p)
{
    char dev[32];
    uint32_t cmd = ARG(1), out = ARG(4);
    psp_str(p, ARG(0), dev, sizeof dev);
    if (strncmp(dev, "ms", 2) == 0 || strncmp(dev, "fatms", 5) == 0) {
        /* register / unregister a callback told of memory stick insertion (in: its UID); it is
           told at once that the stick is in (1). Seen at Red-Wings +0FA2CC. */
        if (cmd == 0x02415821 && ARG(3) >= 4) {
            k_notify_callback(p, psp_r32(p, ARG(2)), 1);
            hle_ret(p, 0);
            return;
        }
        if (cmd == 0x02415822) { hle_ret(p, 0); return; }
        /* out: a word the game keeps and turns into a "stick usable" flag when non-zero
           (Red-Wings +0FAD08..+0FAD3C, after the insert callback): 1 */
        if (cmd == 0x02425824 && out && ARG(5) >= 4) { psp_w32(p, out, 1); hle_ret(p, 0); return; }
        if (cmd == 0x02425818) {                                                         /* SCE_PR_GETDEV: free space, 1 GiB */
            uint32_t info = psp_r32(p, ARG(2));
            psp_w32(p, info, 0x8000);          /* clusters */
            psp_w32(p, info + 4, 0x8000);      /* free clusters */
            psp_w32(p, info + 8, 0x8000);
            psp_w32(p, info + 12, 512);        /* sector size */
            psp_w32(p, info + 16, 64);         /* sectors per cluster */
            hle_ret(p, 0);
            return;
        }
    }
    psp_stop(p, "sceIoDevctl(\"%s\", 0x%08X, in 0x%08X+0x%X, out 0x%08X+0x%X) isn't written yet", dev, cmd, ARG(2), ARG(3), out, ARG(5));
}

static void io_ioctl(psp *p)
{
    k_file *f = file_of(p, ARG(0));
    uint32_t cmd = ARG(1);
    if (!f) { hle_ret(p, IO_EBADF); return; }
    if (f->dev == DEV_DISC) {
        switch (cmd) {
        case 0x01020001: hle_ret(p, 0); return;                                            /* read-ahead setting */
        case 0x01020006: if (ARG(4)) psp_w32(p, ARG(4), f->lba); hle_ret(p, 0); return;    /* the file's first sector */
        case 0x01020007: if (ARG(4)) psp_w32(p, ARG(4), f->size); hle_ret(p, 0); return;   /* its size */
        default: break;
        }
    }
    psp_stop(p, "sceIoIoctl(%s, 0x%08X, in 0x%08X+0x%X, out 0x%08X+0x%X) isn't written yet", f->path, cmd, ARG(2), ARG(3), ARG(4), ARG(5));
}

/* ---- sceUmdUser: the disc is always in and ready ---- */

#define UMD_READY_STATE 0x32u   /* PRESENT | INITED | READY */

static void umd_check_medium(psp *p) { hle_ret(p, p->have_disc ? 1u : 0u); }
static void umd_activate(psp *p)
{
    hle_ret(p, 0);
    if (p->umd_callback) k_notify_callback(p, p->umd_callback, (int)UMD_READY_STATE);
}
static void umd_wait_drive_stat(psp *p) { hle_ret(p, 0); }
static void umd_register_callback(psp *p) { p->umd_callback = ARG(0); hle_ret(p, 0); }
static void umd_unregister_callback(psp *p) { p->umd_callback = 0; hle_ret(p, 0); }
static void umd_replace_prohibit(psp *p) { hle_ret(p, 0); }

const hle_entry hle_io_table[] = {
    {"sceIoOpen", io_open},
    {"sceIoOpenAsync", io_open_async},
    {"sceIoClose", io_close},
    {"sceIoCloseAsync", io_close_async},
    {"sceIoRead", io_read},
    {"sceIoReadAsync", io_read_async},
    {"sceIoWrite", io_write},
    {"sceIoWriteAsync", io_write_async},
    {"sceIoLseek", io_lseek},
    {"sceIoLseekAsync", io_lseek_async},
    {"sceIoWaitAsyncCB", io_wait_async_cb},
    {"sceIoPollAsync", io_poll_async},
    {"sceIoGetstat", io_getstat},
    {"sceIoDopen", io_dopen},
    {"sceIoDread", io_dread},
    {"sceIoDclose", io_dclose},
    {"sceIoMkdir", io_mkdir},
    {"sceIoRename", io_rename},
    {"sceIoSync", io_sync},
    {"sceIoDevctl", io_devctl},
    {"sceIoIoctl", io_ioctl},
    {"sceUmdCheckMedium", umd_check_medium},
    {"sceUmdActivate", umd_activate},
    {"sceUmdWaitDriveStat", umd_wait_drive_stat},
    {"sceUmdRegisterUMDCallBack", umd_register_callback},
    {"sceUmdUnRegisterUMDCallBack", umd_unregister_callback},
    {"sceUmdReplaceProhibit", umd_replace_prohibit},
    {NULL, NULL},
};
