/* Every known version of Final Fantasy IV: The Complete Collection, recognised by content:
   the SHA-1 of PSP_GAME/SYSDIR/EBOOT.BIN, then every file's SHA-1 for verify, and the SHA-1 of
   the decrypted EBOOT.BIN the user provides. A version is one program (one decrypted EBOOT.BIN);
   it may come on several discs, its builds (Japan 1.01: the UMD and the PSN download differ only
   in their system files and the encryption of EBOOT.BIN). The hashes come
   from the user's dumps (rw --cli manifest); see DESIGN.md, "Supported versions". */
#ifndef RW_GAMES_VERSIONS_H
#define RW_GAMES_VERSIONS_H

#include <stdint.h>

typedef struct {
    const char *path;       /* from the disc root, as on the disc */
    uint32_t size;
    const char *sha1;       /* lower-case hex */
    uint32_t lba;           /* its first sector on the disc: a disc folder is laid out the same way */
} rw_file_hash;

typedef struct {
    const char *name;         /* "UMD", "PSN" */
    const char *eboot_sha1;   /* PSP_GAME/SYSDIR/EBOOT.BIN as on the disc (encrypted) */
    const char *image_sha1;   /* the whole ISO as dumped, when known (other dumps may differ) */
    const rw_file_hash *files;
    int nfiles;
} rw_build;

typedef struct {
    const char *id;           /* the PSP title ID, stable: folder names and settings ("ULES01521") */
    const char *name;         /* for people ("Japan 1.01") */
    const char *disc_id;      /* PARAM.SFO DISC_ID */
    const char *disc_version; /* PARAM.SFO DISC_VERSION; NULL until a dump was seen */
    const rw_build *builds;   /* the discs it comes on; none until a dump was seen */
    int nbuilds;
    uint32_t elf_size;        /* the decrypted EBOOT.BIN the user provides (the ~PSP header's ELF size) */
    const char *elf_sha1;     /* its SHA-1; NULL until one was seen */
} rw_version;

extern const rw_version rw_versions[];
extern const int rw_version_count;

const rw_version *versions_by_eboot(const char *sha1_hex, const rw_build **build);
const rw_version *versions_by_id(const char *text);           /* the title ID, hyphen and case ignored */
const rw_version *versions_by_disc_id(const char *disc_id);   /* first entry with that ID */
const rw_version *versions_by_elf(const char *sha1_hex);
const rw_version *versions_by_elf_size(uint32_t size);         /* a hint only: a bad decryption keeps the size */

#endif
