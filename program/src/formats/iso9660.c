/* ISO 9660 reading, from ECMA-119: volume descriptors from block 16 (type 1 primary, 255 the set
   terminator), directory records of variable length that never cross a block boundary (a zero
   length byte means "go to the next block"). Numbers are stored both-endian; the little-endian
   half is read. */
#include "formats/iso9660.h"

#include "core/log.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

/* A directory record at p (len bytes available); false if it is malformed. */
static bool parse_record(const uint8_t *p, size_t avail, iso_entry *e)
{
    size_t nl;
    if (avail < 34 || p[0] < 34 || p[0] > avail) return false;
    nl = p[32];
    if (33 + nl > p[0]) return false;
    e->lba = le32(p + 2);
    e->size = le32(p + 10);
    e->is_dir = (p[25] & 2) != 0;
    if (nl == 1 && (p[33] == 0 || p[33] == 1)) {   /* "." and ".." */
        snprintf(e->name, sizeof e->name, "%s", p[33] ? ".." : ".");
        return true;
    }
    if (nl >= sizeof e->name) nl = sizeof e->name - 1;
    memcpy(e->name, p + 33, nl);
    e->name[nl] = 0;
    {
        char *semi = strchr(e->name, ';');
        if (semi) *semi = 0;
    }
    return true;
}

bool iso_open(iso_fs *fs, storage *image)
{
    uint8_t d[ISO_BLOCK];
    memset(fs, 0, sizeof *fs);
    fs->s = image;
    for (uint32_t b = 16; b < 32; b++) {
        if (!storage_read(image, (uint64_t)b * ISO_BLOCK, d, sizeof d)) return false;
        if (memcmp(d + 1, "CD001", 5) != 0) return false;
        if (d[0] == 255) return false;
        if (d[0] != 1) continue;
        if (!parse_record(d + 156, 34, &fs->root) || !fs->root.is_dir) return false;
        fs->volume_blocks = le32(d + 80);
        memcpy(fs->volume_id, d + 40, 32);
        for (int i = 31; i >= 0 && (fs->volume_id[i] == ' ' || fs->volume_id[i] == 0); i--) fs->volume_id[i] = 0;
        fs->volume_id[32] = 0;
        return true;
    }
    return false;
}

bool iso_list(const iso_fs *fs, const iso_entry *dir, iso_dir_cb cb, void *user)
{
    uint8_t b[ISO_BLOCK];
    uint32_t blocks = (dir->size + ISO_BLOCK - 1) / ISO_BLOCK;
    if (!dir->is_dir) return false;
    for (uint32_t i = 0; i < blocks; i++) {
        size_t pos = 0;
        if (!storage_read(fs->s, ((uint64_t)dir->lba + i) * ISO_BLOCK, b, sizeof b)) return false;
        while (pos < ISO_BLOCK && b[pos]) {
            iso_entry e;
            if (!parse_record(b + pos, ISO_BLOCK - pos, &e)) {
                LOGW(SUB_FILES, "iso: bad directory record at block %u + %u", (unsigned)(dir->lba + i), (unsigned)pos);
                return false;
            }
            pos += b[pos];
            if (strcmp(e.name, ".") == 0 || strcmp(e.name, "..") == 0) continue;
            if (!cb(&e, user)) return true;
        }
    }
    return true;
}

typedef struct { const char *name; size_t len; iso_entry *out; bool found; } find_ctx;

static bool find_cb(const iso_entry *e, void *user)
{
    find_ctx *f = user;
    size_t i;
    if (strlen(e->name) != f->len) return true;
    for (i = 0; i < f->len; i++)
        if (toupper((unsigned char)e->name[i]) != toupper((unsigned char)f->name[i])) return true;
    *f->out = *e;
    f->found = true;
    return false;
}

bool iso_find(const iso_fs *fs, const char *path, iso_entry *out)
{
    iso_entry cur = fs->root;
    while (*path == '/') path++;
    while (*path) {
        const char *slash = strchr(path, '/');
        size_t len = slash ? (size_t)(slash - path) : strlen(path);
        find_ctx f = {path, len, &cur, false};
        iso_entry dir = cur;
        if (!iso_list(fs, &dir, find_cb, &f) || !f.found) return false;
        path += len;
        while (*path == '/') path++;
    }
    *out = cur;
    return true;
}

typedef struct {
    const iso_fs *fs;
    iso_walk_cb cb;
    void *user;
    char path[512];
    bool stop, ok;
    int depth;
} walk_ctx;

static bool walk_cb(const iso_entry *e, void *user)
{
    walk_ctx *w = user;
    size_t base = strlen(w->path);
    if (base + strlen(e->name) + 2 >= sizeof w->path) { w->ok = false; return false; }
    snprintf(w->path + base, sizeof w->path - base, "%s%s", base ? "/" : "", e->name);
    if (e->is_dir) {
        if (++w->depth > 32 || !iso_list(w->fs, e, walk_cb, w)) w->ok = false;   /* a loop or damage */
        w->depth--;
    } else if (!w->cb(w->path, e, w->user)) {
        w->stop = true;
    }
    w->path[base] = 0;
    return w->ok && !w->stop;
}

bool iso_walk(const iso_fs *fs, iso_walk_cb cb, void *user)
{
    walk_ctx w;
    memset(&w, 0, sizeof w);
    w.fs = fs; w.cb = cb; w.user = user; w.ok = true;
    if (!iso_list(fs, &fs->root, walk_cb, &w)) return false;
    return w.ok;
}

storage *iso_file(const iso_fs *fs, const iso_entry *e)
{
    return storage_sub(fs->s, (uint64_t)e->lba * ISO_BLOCK, e->size);
}

uint8_t *iso_read_file(const iso_fs *fs, const char *path, size_t max, size_t *size)
{
    iso_entry e;
    uint8_t *buf;
    if (!iso_find(fs, path, &e) || e.is_dir || e.size > max) return NULL;
    buf = malloc(e.size ? e.size : 1);
    if (!buf) return NULL;
    if (!storage_read(fs->s, (uint64_t)e.lba * ISO_BLOCK, buf, e.size)) { free(buf); return NULL; }
    if (size) *size = e.size;
    return buf;
}
