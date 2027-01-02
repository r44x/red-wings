#include "formats/storage.h"

#include "core/fs.h"
#include "core/log.h"
#include "core/thread.h"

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

/* ---- read-ahead ---- */

#define AH_BLOCK (64u << 10)
#define AH_SLOTS 64             /* 4 MiB kept */
#define AH_WINDOW 8             /* blocks fetched past the end of each read: more than the game's next piece */

enum { AH_EMPTY, AH_BUSY, AH_READY };

typedef struct {
    storage s;
    storage *parent;
    rw_mutex parent_m;           /* parent reads one range at a time */
    rw_mutex m;                  /* everything below */
    rw_cond changed;             /* a slot became ready or empty, the window moved, or quit */
    struct { uint64_t block, used; int state; } slot[AH_SLOTS];
    uint64_t clock;              /* for the least recently used slot */
    uint64_t next, end;          /* the blocks the helper still has to fetch */
    bool quit, helper;
    rw_thread th;
    uint8_t *data;
} ahead_storage;

static int ahead_find(const ahead_storage *a, uint64_t block)
{
    for (int i = 0; i < AH_SLOTS; i++)
        if (a->slot[i].state != AH_EMPTY && a->slot[i].block == block) return i;
    return -1;
}

/* The helper's: fetches a block no slot holds; a->m is held, and let go while parent reads. */
static bool ahead_fetch(ahead_storage *a, uint64_t block)
{
    uint64_t off = block * AH_BLOCK, left = a->s.size - off;
    int k = -1;
    bool ok;
    for (int i = 0; i < AH_SLOTS; i++) {
        if (a->slot[i].state == AH_BUSY) continue;
        if (a->slot[i].state == AH_EMPTY) { k = i; break; }
        if (k < 0 || a->slot[i].used < a->slot[k].used) k = i;
    }
    a->slot[k].block = block;
    a->slot[k].state = AH_BUSY;
    rw_mutex_unlock(&a->m);
    rw_mutex_lock(&a->parent_m);
    ok = storage_read(a->parent, off, a->data + (size_t)k * AH_BLOCK, left < AH_BLOCK ? (size_t)left : AH_BLOCK);
    rw_mutex_unlock(&a->parent_m);
    rw_mutex_lock(&a->m);
    a->slot[k].state = ok ? AH_READY : AH_EMPTY;
    a->slot[k].used = ++a->clock;
    rw_cond_broadcast(&a->changed);
    return ok;
}

static void ahead_helper(void *arg)
{
    ahead_storage *a = arg;
    rw_mutex_lock(&a->m);
    while (!a->quit) {
        if (a->next >= a->end) {
            rw_cond_wait(&a->changed, &a->m);
        } else {
            uint64_t b = a->next++;
            if (ahead_find(a, b) < 0 && !ahead_fetch(a, b)) a->end = a->next;   /* (the reader reports it, if it gets there) */
        }
    }
    rw_mutex_unlock(&a->m);
}

static bool ahead_read(storage *s, uint64_t off, void *buf, size_t n)
{
    ahead_storage *a = (ahead_storage *)s;
    uint8_t *out = buf;
    bool ok = true;
    rw_mutex_lock(&a->m);
    while (n && ok) {
        uint64_t block = off / AH_BLOCK;
        size_t in = (size_t)(off % AH_BLOCK), take = AH_BLOCK - in < n ? AH_BLOCK - in : n;
        int k = ahead_find(a, block);
        if (k < 0) {
            /* the game went elsewhere: the helper stops after its block, or it could take parent_m
               again and again while the game waits (locks aren't fair) */
            uint64_t last = block + 1;
            size_t run;
            a->next = a->end = 0;
            while ((last * AH_BLOCK) < off + n && ahead_find(a, last) < 0) last++;
            run = last * AH_BLOCK - off < n ? (size_t)(last * AH_BLOCK - off) : n;
            rw_mutex_unlock(&a->m);   /* all of it at once, straight to the caller: one seek, and no more than asked */
            rw_mutex_lock(&a->parent_m);
            ok = storage_read(a->parent, off, out, run);
            rw_mutex_unlock(&a->parent_m);
            rw_mutex_lock(&a->m);
            out += run;
            off += run;
            n -= run;
            continue;
        }
        if (a->slot[k].state == AH_BUSY) { rw_cond_wait(&a->changed, &a->m); continue; }
        a->slot[k].used = ++a->clock;
        memcpy(out, a->data + (size_t)k * AH_BLOCK + in, take);
        out += take;
        off += take;
        n -= take;
    }
    if (ok) {
        uint64_t blocks = (a->s.size + AH_BLOCK - 1) / AH_BLOCK;
        a->next = off / AH_BLOCK;
        a->end = a->next + AH_WINDOW < blocks ? a->next + AH_WINDOW : blocks;
        rw_cond_broadcast(&a->changed);
    }
    rw_mutex_unlock(&a->m);
    return ok;
}

static void ahead_close(storage *s)
{
    ahead_storage *a = (ahead_storage *)s;
    rw_mutex_lock(&a->m);
    a->quit = true;
    rw_cond_broadcast(&a->changed);
    rw_mutex_unlock(&a->m);
    if (a->helper) rw_thread_join(a->th);
    storage_close(a->parent);
    free(a->data);
    free(a);
}

storage *storage_ahead(storage *parent)
{
    ahead_storage *a = calloc(1, sizeof *a);
    if (!a || !parent) { free(a); return NULL; }
    a->data = malloc((size_t)AH_SLOTS * AH_BLOCK);
    if (!a->data) { free(a); return NULL; }
    a->s.size = parent->size;
    a->s.read = ahead_read;
    a->s.close = ahead_close;
    a->parent = parent;
    rw_mutex_init(&a->parent_m);
    rw_mutex_init(&a->m);
    rw_cond_init(&a->changed);
    a->helper = rw_thread_start(&a->th, ahead_helper, a, "disc");   /* without it, only what was read is kept */
    return &a->s;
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
