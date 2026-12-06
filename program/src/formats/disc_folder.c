/* A disc folder read as an ISO 9660 image (see disc_folder.h). The image follows ECMA-119 as far
   as the ISO reader and the game need it: the primary volume descriptor at block 16, the set
   terminator at 17, directories from block 18 with "." and ".." first and records never crossing
   a block, file names with ";1". There are no path tables (nothing here reads them). */
#include "formats/disc_folder.h"

#include "core/fs.h"
#include "core/log.h"
#include "formats/iso9660.h"
#include "formats/psp_elf.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_DEPTH 8
#define MAX_NODES 4096
#define FIRST_DIR_BLOCK 18u   /* after the primary volume descriptor (16) and the terminator (17) */

typedef struct node node;
struct node {
    char name[128];
    char host[RW_PATH_MAX];
    char rel[512];            /* from the disc root, '/' separated */
    bool is_dir;
    uint32_t size;            /* a file's bytes; a directory's records, whole blocks */
    uint32_t lba;
    bool placed;
    node *parent;
    node **kids;
    int nkids, cap;
};

typedef struct {
    uint32_t lba, nblocks, size;
    uint8_t *mem;             /* made-up blocks (descriptors, directories), or NULL */
    char *host;               /* a file's path in the folder */
    FILE *f;                  /* opened on first read */
} extent;

typedef struct {
    storage s;
    extent *e;
    int n;
} folder_image;

static void set_err(char *err, size_t cap, const char *msg)
{
    if (err && cap) snprintf(err, cap, "%s", msg);
}

static int cmp_ci(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        int x = toupper((unsigned char)*a), y = toupper((unsigned char)*b);
        if (x != y) return x - y;
    }
    return toupper((unsigned char)*a) - toupper((unsigned char)*b);
}

/* ---- the folder's tree ---- */

typedef struct { node *dir; int *count; bool ok; } list_ctx;

static bool add_child(const char *name, bool is_dir, void *user)
{
    list_ctx *c = user;
    node *k;
    int64_t size = 0;
    char host[RW_PATH_MAX], rel[512];
    if (name[0] == '.' || strlen(name) >= sizeof k->name) return true;
    if (!fs_join(host, c->dir->host, name)) return true;
    snprintf(rel, sizeof rel, "%s%s%s", c->dir->rel, c->dir->rel[0] ? "/" : "", name);
    if (!is_dir) {
        size = fs_size(host);
        if (size < 0 || size > (int64_t)UINT32_MAX) return true;
        /* the user's decrypted EBOOT.BIN (EBOOT.BIN.dec...) isn't part of the disc; an ELF in
           EBOOT.BIN's own place is (a folder where the decrypted file replaced the original) */
        if (cmp_ci(rel, "PSP_GAME/SYSDIR/EBOOT.BIN") != 0 && psp_elf_sniff(host)) return true;
    }
    if (++*c->count > MAX_NODES) { c->ok = false; return false; }
    if (c->dir->nkids == c->dir->cap) {
        int cap = c->dir->cap ? c->dir->cap * 2 : 8;
        node **kids = realloc(c->dir->kids, (size_t)cap * sizeof *kids);
        if (!kids) { c->ok = false; return false; }
        c->dir->kids = kids;
        c->dir->cap = cap;
    }
    k = calloc(1, sizeof *k);
    if (!k) { c->ok = false; return false; }
    snprintf(k->name, sizeof k->name, "%s", name);
    snprintf(k->host, sizeof k->host, "%s", host);
    snprintf(k->rel, sizeof k->rel, "%s", rel);
    k->is_dir = is_dir;
    k->size = (uint32_t)size;
    k->parent = c->dir;
    c->dir->kids[c->dir->nkids++] = k;
    return true;
}

static int cmp_node(const void *a, const void *b)
{
    return cmp_ci((*(node *const *)a)->name, (*(node *const *)b)->name);
}

static bool read_tree(node *dir, int depth, int *count)
{
    list_ctx c = {dir, count, true};
    if (!fs_list_dir(dir->host, add_child, &c) || !c.ok) return false;
    qsort(dir->kids, (size_t)dir->nkids, sizeof *dir->kids, cmp_node);   /* ISO 9660 order, and the same every run */
    for (int i = 0; i < dir->nkids; i++)
        if (dir->kids[i]->is_dir && (depth + 1 >= MAX_DEPTH || !read_tree(dir->kids[i], depth + 1, count))) return false;
    return true;
}

/* Frees what a node holds (the root lives on the caller's stack); its children wholly. */
static void free_tree(node *n)
{
    for (int i = 0; i < n->nkids; i++) {
        free_tree(n->kids[i]);
        free(n->kids[i]);
    }
    free(n->kids);
    n->kids = NULL;
    n->nkids = n->cap = 0;
}

static node *find_kid(const node *dir, const char *name, bool is_dir)
{
    for (int i = 0; i < dir->nkids; i++)
        if (dir->kids[i]->is_dir == is_dir && cmp_ci(dir->kids[i]->name, name) == 0) return dir->kids[i];
    return NULL;
}

/* ---- sizes and places ---- */

static uint32_t blocks_of(uint32_t bytes) { return (uint32_t)(((uint64_t)bytes + ISO_BLOCK - 1) / ISO_BLOCK); }

static size_t record_len(const node *k)
{
    size_t nl = strlen(k->name) + (k->is_dir ? 0 : 2);   /* files carry ";1" */
    size_t len = 33 + nl;
    return len + (len & 1);
}

/* A directory's records, packed so that none crosses a block. */
static uint32_t dir_bytes(const node *d)
{
    uint32_t blocks = 1, pos = 68;   /* "." and ".." (34 bytes each) */
    for (int i = 0; i < d->nkids; i++) {
        size_t len = record_len(d->kids[i]);
        if (pos + len > ISO_BLOCK) { blocks++; pos = 0; }
        pos += (uint32_t)len;
    }
    return blocks * ISO_BLOCK;
}

static void place_dirs(node *d, uint32_t *next)
{
    d->size = dir_bytes(d);
    d->lba = *next;
    *next += blocks_of(d->size);
    for (int i = 0; i < d->nkids; i++)
        if (d->kids[i]->is_dir) place_dirs(d->kids[i], next);
}

typedef struct { node **f; int n, cap; } file_list;

static bool collect_files(node *d, file_list *l)
{
    for (int i = 0; i < d->nkids; i++) {
        node *k = d->kids[i];
        if (k->is_dir) {
            if (!collect_files(k, l)) return false;
            continue;
        }
        if (l->n == l->cap) {
            int cap = l->cap ? l->cap * 2 : 32;
            node **f = realloc(l->f, (size_t)cap * sizeof *f);
            if (!f) return false;
            l->f = f;
            l->cap = cap;
        }
        l->f[l->n++] = k;
    }
    return true;
}

static int cmp_lba(const void *a, const void *b)
{
    const node *x = *(node *const *)a, *y = *(node *const *)b;
    return x->lba < y->lba ? -1 : x->lba > y->lba;
}

/* Puts the files the layout names at their disc sectors; false (nothing kept) if any would
   overlap the directories or another file. */
static bool place_by_layout(file_list *l, uint32_t meta_end, const rw_file_hash *layout, int nlayout)
{
    node **placed = malloc((size_t)(l->n ? l->n : 1) * sizeof *placed);
    int np = 0;
    bool ok = placed != NULL;
    for (int i = 0; ok && i < l->n; i++) {
        for (int j = 0; j < nlayout; j++)
            if (cmp_ci(l->f[i]->rel, layout[j].path) == 0) {
                if (layout[j].lba < meta_end) ok = false;
                l->f[i]->lba = layout[j].lba;
                l->f[i]->placed = true;
                placed[np++] = l->f[i];
                break;
            }
    }
    if (ok && np > 1) {
        qsort(placed, (size_t)np, sizeof *placed, cmp_lba);
        for (int i = 1; i < np; i++)
            if ((uint64_t)placed[i - 1]->lba + blocks_of(placed[i - 1]->size) > placed[i]->lba) ok = false;
    }
    if (!ok)
        for (int i = 0; i < l->n; i++) l->f[i]->placed = false;
    free(placed);
    return ok;
}

/* ---- the made-up blocks ---- */

static void put_both32(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; i++) {
        p[i] = (uint8_t)(v >> (8 * i));
        p[7 - i] = (uint8_t)(v >> (8 * i));
    }
}

static void put_both16(uint8_t *p, uint16_t v)
{
    p[0] = p[3] = (uint8_t)v;
    p[1] = p[2] = (uint8_t)(v >> 8);
}

/* One directory record for target; name "\0" is ".", "\1" is "..". Returns its length. */
static size_t put_record(uint8_t *p, const node *target, const char *name)
{
    size_t nl = strlen(name);
    size_t len;
    if (nl == 0) nl = 1;   /* "." is the single byte 0 */
    if (!target->is_dir && name[0] > 1) nl += 2;
    len = 33 + nl;
    len += len & 1;
    memset(p, 0, len);
    p[0] = (uint8_t)len;
    put_both32(p + 2, target->lba);
    put_both32(p + 10, target->size);
    p[25] = target->is_dir ? 2 : 0;
    put_both16(p + 28, 1);   /* volume sequence number */
    p[32] = (uint8_t)nl;
    if (name[0] <= 1) {
        p[33] = (uint8_t)name[0];
    } else {
        memcpy(p + 33, name, strlen(name));
        if (!target->is_dir) memcpy(p + 33 + strlen(name), ";1", 2);
    }
    return len;
}

static uint8_t *make_dir(const node *d)
{
    uint8_t *b = calloc(1, d->size);
    size_t pos = 0, block = 0;
    if (!b) return NULL;
    pos += put_record(b, d, "");
    pos += put_record(b + pos, d->parent ? d->parent : d, "\1");
    for (int i = 0; i < d->nkids; i++) {
        size_t len = record_len(d->kids[i]);
        if (pos + len > ISO_BLOCK) { block++; pos = 0; }
        put_record(b + block * ISO_BLOCK + pos, d->kids[i], d->kids[i]->name);
        pos += len;
    }
    return b;
}

static char *dup_str(const char *s)
{
    size_t n = strlen(s) + 1;
    char *d = malloc(n);
    if (d) memcpy(d, s, n);
    return d;
}

static bool add_extent(folder_image *im, int *cap, uint32_t lba, uint32_t nblocks, uint32_t size, uint8_t *mem, const char *host)
{
    extent *e;
    if (im->n == *cap) {
        int c = *cap ? *cap * 2 : 64;
        e = realloc(im->e, (size_t)c * sizeof *e);
        if (!e) { free(mem); return false; }
        im->e = e;
        *cap = c;
    }
    e = &im->e[im->n];
    memset(e, 0, sizeof *e);
    e->lba = lba;
    e->nblocks = nblocks;
    e->size = size;
    e->mem = mem;
    if (host && !(e->host = dup_str(host))) return false;
    if (!mem && !host) return false;
    im->n++;
    return true;
}

static bool add_dirs(folder_image *im, int *cap, const node *d)
{
    if (!add_extent(im, cap, d->lba, blocks_of(d->size), d->size, make_dir(d), NULL)) return false;
    for (int i = 0; i < d->nkids; i++)
        if (d->kids[i]->is_dir && !add_dirs(im, cap, d->kids[i])) return false;
    return true;
}

static int cmp_extent(const void *a, const void *b)
{
    const extent *x = a, *y = b;
    return x->lba < y->lba ? -1 : x->lba > y->lba;
}

/* ---- reading ---- */

/* The first extent that ends after block blk (sorted, not overlapping); im->n if none. */
static int extent_at(const folder_image *im, uint64_t blk)
{
    int lo = 0, hi = im->n;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if ((uint64_t)im->e[mid].lba + im->e[mid].nblocks <= blk) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

static bool folder_read(storage *s, uint64_t off, void *buf, size_t n)
{
    folder_image *im = (folder_image *)s;
    uint8_t *out = buf;
    while (n) {
        int i = extent_at(im, off / ISO_BLOCK);
        extent *e = i < im->n ? &im->e[i] : NULL;
        uint64_t start = e ? (uint64_t)e->lba * ISO_BLOCK : s->size;
        size_t chunk;
        if (off < start) {   /* between extents: zeros */
            chunk = start - off < n ? (size_t)(start - off) : n;
            memset(out, 0, chunk);
        } else {
            uint64_t in = off - start, span = (uint64_t)e->nblocks * ISO_BLOCK;
            size_t data;
            chunk = span - in < n ? (size_t)(span - in) : n;
            data = in < e->size ? (e->size - in < chunk ? (size_t)(e->size - in) : chunk) : 0;
            if (data) {
                if (e->mem) {
                    memcpy(out, e->mem + in, data);
                } else {
                    if (!e->f && !(e->f = fs_open(e->host, "rb"))) {
                        LOGE(SUB_FILES, "disc folder: cannot open %s", e->host);
                        return false;
                    }
                    if (!fs_seek(e->f, (int64_t)in) || fread(out, 1, data, e->f) != data) {
                        LOGE(SUB_FILES, "disc folder: %s is shorter than when it was listed", e->host);
                        return false;
                    }
                }
            }
            memset(out + data, 0, chunk - data);
        }
        out += chunk;
        off += chunk;
        n -= chunk;
    }
    return true;
}

static void folder_close(storage *s)
{
    folder_image *im = (folder_image *)s;
    for (int i = 0; i < im->n; i++) {
        if (im->e[i].f) fclose(im->e[i].f);
        free(im->e[i].mem);
        free(im->e[i].host);
    }
    free(im->e);
    free(im);
}

/* ---- opening ---- */

bool disc_folder_sniff(const char *dir)
{
    node root, *game;
    int count = 0;
    list_ctx c = {&root, &count, true};
    bool ok = false;
    memset(&root, 0, sizeof root);
    if (!fs_is_dir(dir)) return false;
    snprintf(root.host, sizeof root.host, "%s", dir);
    root.is_dir = true;
    if (fs_list_dir(dir, add_child, &c) && (game = find_kid(&root, "PSP_GAME", true)) != NULL) {
        list_ctx g = {game, &count, true};
        ok = fs_list_dir(game->host, add_child, &g) && find_kid(game, "PARAM.SFO", false) != NULL;
    }
    free_tree(&root);
    return ok;
}

storage *disc_folder_open(const char *dir, const rw_file_hash *layout, int nlayout, char *err, size_t cap)
{
    node root;
    file_list files = {NULL, 0, 0};
    folder_image *im = NULL;
    int count = 0, ecap = 0;
    uint32_t next = FIRST_DIR_BLOCK, end;
    uint8_t *pvd = NULL, *term = NULL;
    bool ok = false, by_layout = false;

    memset(&root, 0, sizeof root);
    snprintf(root.host, sizeof root.host, "%s", dir);
    root.is_dir = true;
    if (!read_tree(&root, 0, &count)) { set_err(err, cap, "cannot read the folder (or it is too deep or too large)"); goto done; }
    if (!find_kid(&root, "PSP_GAME", true)) { set_err(err, cap, "not a disc folder (no PSP_GAME)"); goto done; }
    place_dirs(&root, &next);
    if (!collect_files(&root, &files)) { set_err(err, cap, "out of memory"); goto done; }

    end = next;
    if (layout && !(by_layout = place_by_layout(&files, next, layout, nlayout)))
        LOGW(SUB_FILES, "disc folder %s: its files don't fit the version's disc layout; laid out in order instead", dir);
    for (int i = 0; i < files.n; i++)
        if (files.f[i]->placed && files.f[i]->lba + blocks_of(files.f[i]->size) > end) end = files.f[i]->lba + blocks_of(files.f[i]->size);
    for (int i = 0; i < files.n; i++) {   /* the rest after the highest sector used */
        node *f = files.f[i];
        if (f->placed) continue;
        if ((uint64_t)end + blocks_of(f->size) > UINT32_MAX / ISO_BLOCK) { set_err(err, cap, "the folder is too large for a disc image"); goto done; }
        f->lba = end;
        end += blocks_of(f->size);
    }

    im = calloc(1, sizeof *im);
    pvd = calloc(1, ISO_BLOCK);
    term = calloc(1, ISO_BLOCK);
    if (!im || !pvd || !term) { set_err(err, cap, "out of memory"); goto done; }
    pvd[0] = 1;
    memcpy(pvd + 1, "CD001", 5);
    pvd[6] = 1;
    memset(pvd + 8, ' ', 64);              /* system and volume identifiers: none */
    put_both32(pvd + 80, end);             /* volume space size */
    put_both16(pvd + 120, 1);              /* volume set size */
    put_both16(pvd + 124, 1);              /* volume sequence number */
    put_both16(pvd + 128, ISO_BLOCK);      /* logical block size */
    put_record(pvd + 156, &root, "");
    pvd[881] = 1;                          /* file structure version */
    term[0] = 255;
    memcpy(term + 1, "CD001", 5);
    term[6] = 1;
    if (!add_extent(im, &ecap, 16, 1, ISO_BLOCK, pvd, NULL)) { pvd = NULL; goto oom; }
    pvd = NULL;
    if (!add_extent(im, &ecap, 17, 1, ISO_BLOCK, term, NULL)) { term = NULL; goto oom; }
    term = NULL;
    if (!add_dirs(im, &ecap, &root)) goto oom;
    for (int i = 0; i < files.n; i++)
        if (files.f[i]->size && !add_extent(im, &ecap, files.f[i]->lba, blocks_of(files.f[i]->size), files.f[i]->size, NULL, files.f[i]->host)) goto oom;
    qsort(im->e, (size_t)im->n, sizeof *im->e, cmp_extent);
    im->s.size = (uint64_t)end * ISO_BLOCK;
    im->s.read = folder_read;
    im->s.close = folder_close;
    LOGI(SUB_FILES, "disc folder %s: %d files, %u blocks%s", dir, files.n, (unsigned)end,
         by_layout ? ", laid out as on the disc" : "");
    ok = true;
    goto done;
oom:
    set_err(err, cap, "out of memory");
done:
    free(pvd);
    free(term);
    free(files.f);
    free_tree(&root);
    if (!ok && im) { folder_close(&im->s); im = NULL; }
    return im ? &im->s : NULL;
}
