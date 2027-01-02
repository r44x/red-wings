/* A PSP game dump (ISO, CHD, or a folder of the disc's files): opens it, reads UMD_DATA.BIN and PARAM.SFO, and
   recognises the version by the SHA-1 of EBOOT.BIN. Also verify (every file against the version's
   recorded hashes) and extract (every file to a folder). */
#ifndef RW_FORMATS_PSP_DISC_H
#define RW_FORMATS_PSP_DISC_H

#include "formats/iso9660.h"
#include "formats/storage.h"
#include "games/versions.h"

typedef enum { DUMP_ISO, DUMP_CHD, DUMP_FOLDER } dump_kind;

typedef struct {
    dump_kind kind;
    storage *file;              /* the dump file (NULL for a folder) */
    storage *image;             /* the 2048-byte-block image (the file itself for ISO; made up for a folder) */
    iso_fs fs;
    char chd_info[96];          /* CHD: type, codecs, hunk size */
    char umd_data[64];          /* UMD_DATA.BIN's first field ("ULES-01521"), if present */
    char disc_id[16];
    char disc_version[16];
    char title[128];
    char eboot_sha1[41];
    uint32_t eboot_size;
    uint32_t eboot_elf_size;    /* the ~PSP header's size of the ELF inside (what the decrypted file must be) */
    bool eboot_decrypted;       /* a folder whose EBOOT.BIN is the decrypted ELF itself */
    const rw_version *ver;      /* recognised by EBOOT.BIN; NULL if not */
    const rw_build *build;      /* which disc of it (UMD, PSN) */
    const rw_version *same_id;  /* a known entry with this DISC_ID (an unrecognised build of it) */
} psp_disc;

/* Cheap check: a file starting as ISO 9660 or CHD, or a folder with PSP_GAME/PARAM.SFO. */
bool psp_disc_sniff(const char *path, dump_kind *kind);

/* Opens and identifies. On failure err says why, for the CLI and launcher. */
bool psp_disc_open(psp_disc *d, const char *path, char *err, size_t cap);
/* For playing: what the game reads next is fetched ahead on a thread (storage_ahead), so a slow
   drive or a CHD's decompression doesn't hold up the picture while a scene loads. */
void psp_disc_read_ahead(psp_disc *d);
void psp_disc_close(psp_disc *d);

/* One line per file: status is "ok", "differs", "missing" or "extra". */
typedef void (*psp_verify_cb)(const char *path, const char *status, void *user);
typedef struct {
    int files, ok, differs, missing, extra;
    bool image_known;           /* the version records the whole image's hash (never for a folder) */
    bool image_match;
    char image_sha1[41];
} psp_verify_result;
/* Hashes every file (and the whole image when the version records one). False if the dump is
   unrecognised or unreadable. */
bool psp_disc_verify(psp_disc *d, psp_verify_cb cb, void *user, psp_verify_result *r);

/* Writes every file under out_dir (created), keeping the disc's folders; skips SYSDIR/UPDATE (the
   firmware updater) and INSDIR (encrypted install copy), which the game doesn't need. */
typedef void (*psp_extract_cb)(const char *path, uint32_t size, void *user);
bool psp_disc_extract(psp_disc *d, const char *out_dir, psp_extract_cb cb, void *user);

/* For rw --cli manifest: every file's path, size, first sector and SHA-1. */
typedef void (*psp_manifest_cb)(const char *path, uint32_t size, uint32_t lba, const char *sha1_hex, void *user);
bool psp_disc_manifest(psp_disc *d, psp_manifest_cb cb, void *user);

#endif
