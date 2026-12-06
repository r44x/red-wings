/* The CHD reader on hand-built CHD v5 files (tests/mkvec_chd.py): DVD type with lzma, zlib, flac,
   uncompressed and self-referencing hunks; CD type with cdzl and cdlz. No game data. */
#include "test.h"

#include "crypto/sha1.h"
#include "formats/chd.h"
#include "formats/storage.h"

#include <stdint.h>

#include "chd_vectors.h"

static void image_sha1(storage *img, char hex[41])
{
    static uint8_t buf[64 * 1024];
    sha1_ctx c;
    uint8_t dg[20];
    uint64_t off = 0;
    sha1_init(&c);
    while (off < img->size) {
        /* odd-sized reads so they straddle hunks and sectors */
        size_t n = img->size - off < 3001 ? (size_t)(img->size - off) : 3001;
        CHECK(storage_read(img, off, buf, n));
        sha1_update(&c, buf, n);
        off += n;
    }
    sha1_final(&c, dg);
    sha1_hex(dg, hex);
}

static void test_dvd(void)
{
    storage *file = storage_memory(CHD_DVD, sizeof CHD_DVD);
    char err[160], hex[41], desc[96];
    storage *img = chd_open_image(file, err, sizeof err);
    uint8_t b[16];
    CHECK(img != NULL);
    if (!img) { fprintf(stderr, "%s\n", err); storage_close(file); return; }
    CHECK(img->size == CHD_DVD_LOGICAL);
    image_sha1(img, hex);
    CHECK_STR(hex, CHD_DVD_SHA1);
    CHECK(!storage_read(img, CHD_DVD_LOGICAL - 4, b, 8));   /* past the end */
    chd_describe(img, desc, sizeof desc);
    CHECK(strncmp(desc, "DVD, codecs lzma zlib huff flac", 31) == 0);
    storage_close(img);
    storage_close(file);
}

static void test_cd(void)
{
    storage *file = storage_memory(CHD_CD, sizeof CHD_CD);
    char err[160], hex[41];
    storage *img = chd_open_image(file, err, sizeof err);
    CHECK(img != NULL);
    if (!img) { fprintf(stderr, "%s\n", err); storage_close(file); return; }
    CHECK(img->size == (uint64_t)CHD_CD_SECTORS * 2048);
    image_sha1(img, hex);
    CHECK_STR(hex, CHD_CD_SHA1);
    storage_close(img);
    storage_close(file);
}

static void test_bad(void)
{
    static uint8_t copy[sizeof CHD_DVD];
    char err[160];
    storage *file, *img;
    /* a damaged hunk: the CRC catches it */
    memcpy(copy, CHD_DVD, sizeof copy);
    copy[124 + 40] ^= 0x55;   /* inside hunk 0's compressed data */
    file = storage_memory(copy, sizeof copy);
    img = chd_open_image(file, err, sizeof err);
    CHECK(img != NULL);
    if (img) {
        uint8_t b[16];
        CHECK(!storage_read(img, 0, b, sizeof b));
        CHECK(storage_read(img, 4096, b, sizeof b));   /* the other hunks still read */
        storage_close(img);
    }
    storage_close(file);
    /* an unknown codec is named */
    memcpy(copy, CHD_DVD, sizeof copy);
    memcpy(copy + 16, "abcd", 4);
    file = storage_memory(copy, sizeof copy);
    CHECK(chd_open_image(file, err, sizeof err) == NULL && strstr(err, "abcd") != NULL);
    storage_close(file);
    /* version 4 is refused */
    memcpy(copy, CHD_DVD, sizeof copy);
    copy[15] = 4;
    file = storage_memory(copy, sizeof copy);
    CHECK(chd_open_image(file, err, sizeof err) == NULL);
    storage_close(file);
    /* a parent CHD is refused */
    memcpy(copy, CHD_DVD, sizeof copy);
    copy[110] = 1;
    file = storage_memory(copy, sizeof copy);
    CHECK(chd_open_image(file, err, sizeof err) == NULL && strstr(err, "parent") != NULL);
    storage_close(file);
}

int main(void)
{
    test_dvd();
    test_cd();
    test_bad();
    TEST_DONE();
}
