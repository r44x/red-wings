#include "formats/storage.h"

#include "core/fs.h"
#include "core/log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { storage s; FILE *f; } file_storage;
typedef struct { storage s; storage *parent; uint64_t off; } sub_storage;
typedef struct { storage s; uint8_t *data; } mem_storage;

static bool file_read(storage *s, uint64_t off, void *buf, size_t n)
{
    file_storage *fs = (file_storage *)s;
    return fs_seek(fs->f, (int64_t)off) && fread(buf, 1, n, fs->f) == n;
}

static void file_close(storage *s)
{
    fclose(((file_storage *)s)->f);
    free(s);
}

storage *storage_open_file(const char *path)
{
    int64_t size = fs_size(path);
    FILE *f;
    file_storage *fs;
    if (size < 0 || !(f = fs_open(path, "rb"))) {
        LOGW(SUB_FILES, "cannot open %s", path);
        return NULL;
    }
    fs = calloc(1, sizeof *fs);
    if (!fs) { fclose(f); return NULL; }
    fs->s.size = (uint64_t)size;
    fs->s.read = file_read;
    fs->s.close = file_close;
    fs->f = f;
    return &fs->s;
}

static bool sub_read(storage *s, uint64_t off, void *buf, size_t n)
{
    sub_storage *ss = (sub_storage *)s;
    return storage_read(ss->parent, ss->off + off, buf, n);
}

static void plain_close(storage *s) { free(s); }

storage *storage_sub(storage *parent, uint64_t off, uint64_t size)
{
    sub_storage *ss;
    if (!parent || off > parent->size || size > parent->size - off) return NULL;
    ss = calloc(1, sizeof *ss);
    if (!ss) return NULL;
    ss->s.size = size;
    ss->s.read = sub_read;
    ss->s.close = plain_close;
    ss->parent = parent;
    ss->off = off;
    return &ss->s;
}

static bool mem_read(storage *s, uint64_t off, void *buf, size_t n)
{
    memcpy(buf, ((mem_storage *)s)->data + off, n);
    return true;
}

static void mem_close(storage *s)
{
    free(((mem_storage *)s)->data);
    free(s);
}

storage *storage_memory(const void *data, size_t n)
{
    mem_storage *ms = calloc(1, sizeof *ms);
    if (!ms) return NULL;
    ms->data = malloc(n ? n : 1);
    if (!ms->data) { free(ms); return NULL; }
    if (n) memcpy(ms->data, data, n);
    ms->s.size = n;
    ms->s.read = mem_read;
    ms->s.close = mem_close;
    return &ms->s;
}

bool storage_read(storage *s, uint64_t off, void *buf, size_t n)
{
    if (!s || off > s->size || n > s->size - off) return false;
    if (!n) return true;
    return s->read(s, off, buf, n);
}

void storage_close(storage *s)
{
    if (s) s->close(s);
}
