#include "games/versions.h"

#include <ctype.h>
#include <string.h>

/* Filled from the user's dumps with rw --cli manifest <dump> (hashes only, never data). */
#include "games/versions_files.inc"

#define FILES(a) a, (int)(sizeof a / sizeof a[0])

static const rw_build builds_ULES01521[] = {
    {"UMD", "f021452986c528cf1f99e1e68f1a1737c00ae153", "01fff7e72868c0a0f6e816ff8d1926517ba62582", FILES(files_ULES01521)},
};
/* The UMD and the PSN download: the same game files and decrypted program; PARAM.SFO, the
   encryption of EBOOT.BIN, OPNSSMP.BIN and SYSDIR/UPDATE differ. */
static const rw_build builds_NPJH50414[] = {
    {"UMD", "646486af09132e980df1ec8b731f6a526ec5792d", "c734cba82fde0137f3cc7aa5f9ef90eddb35ca7c", FILES(files_NPJH50414_umd)},
    {"PSN", "7dbca1dfcffce610a4c41ecab97c373510939db5", "9bfede8f32beb95d180b0454a1c9146814d97a3a", FILES(files_NPJH50414_psn)},
};
static const rw_build builds_ULUS10560[] = {
    {"UMD", "59395d25a7da2f826817704b2b0b9a94f52a4a4d", "e5147d5fcc300e4480120ccd0ea5dc4bc042cc51", FILES(files_ULUS10560)},
};

const rw_version rw_versions[] = {
    {"ULES01521", "Europe 1.00", "ULES01521", "1.00", FILES(builds_ULES01521), 3752005u, "9988c3bef20ecbb1ccf400d57648e1cc31a9c398"},
    {"NPJH50414", "Japan 1.01", "NPJH50414", "1.01", FILES(builds_NPJH50414), 3752349u, "eb1ef209264316eb3b9bf10f4df75f94e290704d"},
    {"ULUS10560", "USA 1.00", "ULUS10560", "1.00", FILES(builds_ULUS10560), 3752069u, "97900cd59e232e63acda19b219829226580fbad2"},
};
const int rw_version_count = (int)(sizeof rw_versions / sizeof rw_versions[0]);

const rw_version *versions_by_eboot(const char *sha1_hex, const rw_build **build)
{
    for (int i = 0; i < rw_version_count; i++)
        for (int b = 0; b < rw_versions[i].nbuilds; b++)
            if (strcmp(rw_versions[i].builds[b].eboot_sha1, sha1_hex) == 0) {
                if (build) *build = &rw_versions[i].builds[b];
                return &rw_versions[i];
            }
    return NULL;
}

/* "ULUS10560", "ULUS-10560" or "ulus10560": the title ID with or without its hyphen, any case. */
const rw_version *versions_by_id(const char *text)
{
    char id[16];
    size_t n = 0;
    for (const char *c = text; *c && n + 1 < sizeof id; c++)
        if (*c != '-') id[n++] = (char)toupper((unsigned char)*c);
    id[n] = 0;
    for (int i = 0; i < rw_version_count; i++)
        if (strcmp(rw_versions[i].id, id) == 0) return &rw_versions[i];
    return NULL;
}

const rw_version *versions_by_disc_id(const char *disc_id)
{
    for (int i = 0; i < rw_version_count; i++)
        if (strcmp(rw_versions[i].disc_id, disc_id) == 0) return &rw_versions[i];
    return NULL;
}

const rw_version *versions_by_elf(const char *sha1_hex)
{
    for (int i = 0; i < rw_version_count; i++)
        if (rw_versions[i].elf_sha1 && strcmp(rw_versions[i].elf_sha1, sha1_hex) == 0) return &rw_versions[i];
    return NULL;
}

const rw_version *versions_by_elf_size(uint32_t size)
{
    for (int i = 0; i < rw_version_count; i++)
        if (rw_versions[i].elf_size && rw_versions[i].elf_size == size) return &rw_versions[i];
    return NULL;
}
