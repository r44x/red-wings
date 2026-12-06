/* What the games folder holds, per version: a dump (ISO, CHD or a folder of the disc's files) and the user's decrypted EBOOT.BIN,
   both recognised by content (any names, any subfolders). A version is ready when it has both. */
#ifndef RW_GAMES_LIBRARY_H
#define RW_GAMES_LIBRARY_H

#include "core/fs.h"
#include "games/versions.h"

#include <stdbool.h>

#define LIBRARY_MAX 16

typedef struct {
    const rw_version *ver;
    char dump[RW_PATH_MAX];   /* empty if none found; an ISO or CHD is preferred to a folder */
    bool dump_is_folder;
    char elf[RW_PATH_MAX];    /* the decrypted EBOOT.BIN; empty if none found */
} library_version;

typedef struct {
    library_version v[LIBRARY_MAX];
    int n;
    int dumps;                /* .iso / .chd files and disc folders looked at */
    int elfs;                 /* ELF files looked at */
} library;

/* One call per dump or ELF found. ver is what it was recognised as (NULL if not); note says
   what it is, for people ("Europe 1.00, UMD (recognised)", "decrypted EBOOT.BIN of ..."). */
typedef void (*library_file_cb)(const char *path, bool is_elf, const rw_version *ver, const char *note, void *user);

void library_scan(library *lib, const char *dir, library_file_cb cb, void *user);
const library_version *library_find(const library *lib, const rw_version *ver);
bool library_ready(const library_version *v);

/* Recognises one ELF file; fills note (cap bytes). */
const rw_version *library_identify_elf(const char *path, char *note, size_t cap);

#endif
