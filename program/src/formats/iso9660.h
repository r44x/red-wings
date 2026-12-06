/* ISO 9660 (ECMA-119) as UMD and PSN images use it: 2048-byte logical blocks, the primary volume
   descriptor at block 16, plain 8.3-style names with ";1" versions (Joliet and Rock Ridge are
   not used on PSP discs). */
#ifndef RW_FORMATS_ISO9660_H
#define RW_FORMATS_ISO9660_H

#include "formats/storage.h"

#define ISO_BLOCK 2048u

typedef struct {
    uint32_t lba;       /* first block */
    uint32_t size;      /* bytes */
    bool is_dir;
    char name[128];     /* without the ";1" version */
} iso_entry;

typedef struct {
    storage *s;         /* the 2048-byte-block image; not owned */
    iso_entry root;
    uint32_t volume_blocks;
    char volume_id[33];
} iso_fs;

bool iso_open(iso_fs *fs, storage *image);

/* path: '/'-separated, compared case-insensitively ("PSP_GAME/SYSDIR/EBOOT.BIN"). */
bool iso_find(const iso_fs *fs, const char *path, iso_entry *out);

/* Calls cb for each entry of dir (not "." or ".."); return false from cb to stop. */
typedef bool (*iso_dir_cb)(const iso_entry *e, void *user);
bool iso_list(const iso_fs *fs, const iso_entry *dir, iso_dir_cb cb, void *user);

/* Calls cb for every file below dir, with its '/'-separated path from the root, depth first in
   directory order. */
typedef bool (*iso_walk_cb)(const char *path, const iso_entry *e, void *user);
bool iso_walk(const iso_fs *fs, iso_walk_cb cb, void *user);

/* The file's bytes as a storage window over the image (close it with storage_close). */
storage *iso_file(const iso_fs *fs, const iso_entry *e);

/* Reads a whole file of at most max bytes into a new buffer (free it). */
uint8_t *iso_read_file(const iso_fs *fs, const char *path, size_t max, size_t *size);

#endif
