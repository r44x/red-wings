/* Dump reading: SHA-1 (FIPS 180 vectors), PARAM.SFO, ISO 9660, the PSP disc layer and disc
   folders, on a hand-built image. No game data. */
#include "test.h"

#include "core/fs.h"
#include "crypto/sha1.h"
#include "formats/disc_folder.h"
#include "formats/iso9660.h"
#include "formats/psp_disc.h"
#include "formats/psp_elf.h"
#include "formats/sfo.h"
#include "games/library.h"

#include <stdint.h>

#ifdef _WIN32
#define SEP "\\"
#else
#define SEP "/"
#endif

static void test_sha1(void)
{
    uint8_t d[20];
    char hex[41];
    static char million[1000000];
    sha1("abc", 3, d);
    sha1_hex(d, hex);
    CHECK_STR(hex, "a9993e364706816aba3e25717850c26c9cd0d89d");
    sha1("", 0, d);
    sha1_hex(d, hex);
    CHECK_STR(hex, "da39a3ee5e6b4b0d3255bfef95601890afd80709");
    sha1("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq", 56, d);
    sha1_hex(d, hex);
    CHECK_STR(hex, "84983e441c3bd26ebaae4aa1f95129e5e54670f1");
    memset(million, 'a', sizeof million);
    {   /* in uneven pieces, to exercise the buffering */
        sha1_ctx c;
        size_t off = 0, step = 1;
        sha1_init(&c);
        while (off < sizeof million) {
            size_t n = sizeof million - off < step ? sizeof million - off : step;
            sha1_update(&c, million + off, n);
            off += n;
            step = step * 3 + 1;
        }
        sha1_final(&c, d);
        sha1_hex(d, hex);
        CHECK_STR(hex, "34aa973cd4c4daa4f61eeb2bdbad27316534016f");
    }
}

/* ---- a hand-built PARAM.SFO ---- */
static void put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v) { put16(p, v); put16(p + 2, v >> 16); }
static void put32be(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }

static size_t make_sfo(uint8_t *b)
{
    static const char *const keys[] = {"BOOTABLE", "DISC_ID", "DISC_VERSION", "TITLE"};
    static const char *const vals[] = {NULL, "TEST00001", "1.02", "A Test Game"};
    uint32_t key_off = 20 + 4 * 16, data_off, kpos = 0, dpos = 0;
    memset(b, 0, 512);
    memcpy(b, "\0PSF", 4);
    put32(b + 4, 0x0101);
    for (int i = 0; i < 4; i++) kpos += (uint32_t)strlen(keys[i]) + 1;
    data_off = (key_off + kpos + 3) & ~3u;
    put32(b + 8, key_off);
    put32(b + 12, data_off);
    put32(b + 16, 4);
    kpos = 0;
    for (int i = 0; i < 4; i++) {
        uint8_t *r = b + 20 + i * 16;
        uint32_t len = vals[i] ? (uint32_t)strlen(vals[i]) + 1 : 4, max = (len + 3) & ~3u;
        put16(r, kpos);
        put16(r + 2, vals[i] ? 0x0204 : 0x0404);
        put32(r + 4, len);
        put32(r + 8, max);
        put32(r + 12, dpos);
        memcpy(b + key_off + kpos, keys[i], strlen(keys[i]) + 1);
        if (vals[i]) memcpy(b + data_off + dpos, vals[i], len);
        else put32(b + data_off + dpos, 1);
        kpos += (uint32_t)strlen(keys[i]) + 1;
        dpos += max;
    }
    return data_off + dpos;
}

static void test_sfo(void)
{
    uint8_t b[512];
    size_t n = make_sfo(b);
    sfo s;
    uint32_t v = 0;
    CHECK(sfo_parse(&s, b, n));
    CHECK(s.count == 4);
    CHECK_STR(sfo_str(&s, "DISC_ID"), "TEST00001");
    CHECK_STR(sfo_str(&s, "TITLE"), "A Test Game");
    CHECK(sfo_int(&s, "BOOTABLE", &v) && v == 1);
    CHECK(sfo_str(&s, "BOOTABLE") == NULL);
    CHECK(sfo_str(&s, "MISSING") == NULL);
    CHECK(!sfo_parse(&s, b, 10));
    b[1] = 'X';
    CHECK(!sfo_parse(&s, b, n));
}

/* ---- a hand-built ISO 9660 image: blocks 16 PVD, 17 terminator, 18 root, 19 PSP_GAME,
   20 SYSDIR, 21 UMD_DATA.BIN, 22 PARAM.SFO, 23-24 EBOOT.BIN ---- */
enum { BLOCKS = 25 };
static uint8_t img[BLOCKS * ISO_BLOCK];
static uint8_t eboot[3000];

static size_t record(uint8_t *p, uint32_t lba, uint32_t size, bool dir, const char *name, size_t nl)
{
    size_t len = 33 + nl + ((33 + nl) & 1);
    memset(p, 0, len);
    p[0] = (uint8_t)len;
    put32(p + 2, lba); put32be(p + 6, lba);
    put32(p + 10, size); put32be(p + 14, size);
    p[25] = dir ? 2 : 0;
    put16(p + 28, 1);
    p[32] = (uint8_t)nl;
    memcpy(p + 33, name, nl);
    return len;
}

static void dir_block(uint32_t self, uint32_t parent)
{
    uint8_t *p = img + self * ISO_BLOCK;
    p += record(p, self, ISO_BLOCK, true, "\0", 1);
    record(p, parent, ISO_BLOCK, true, "\1", 1);
}

static size_t dir_used(uint32_t blk)
{
    size_t pos = 0;
    while (img[blk * ISO_BLOCK + pos]) pos += img[blk * ISO_BLOCK + pos];
    return pos;
}

static void add(uint32_t dir, uint32_t lba, uint32_t size, bool is_dir, const char *name)
{
    size_t pos = dir_used(dir);
    record(img + dir * ISO_BLOCK + pos, lba, size, is_dir, name, strlen(name));
}

static void make_iso(size_t sfo_n)
{
    static const char umd[] = "TEST-00001|0123456789ABCDEF|0001|G";
    uint8_t *pvd = img + 16 * ISO_BLOCK;
    memset(img, 0, sizeof img);
    pvd[0] = 1; memcpy(pvd + 1, "CD001", 5); pvd[6] = 1;
    memset(pvd + 40, ' ', 32); memcpy(pvd + 40, "TESTVOL", 7);
    put32(pvd + 80, BLOCKS); put32be(pvd + 84, BLOCKS);
    record(pvd + 156, 18, ISO_BLOCK, true, "\0", 1);
    img[17 * ISO_BLOCK] = 255; memcpy(img + 17 * ISO_BLOCK + 1, "CD001", 5);
    dir_block(18, 18);
    add(18, 19, ISO_BLOCK, true, "PSP_GAME");
    add(18, 21, sizeof umd - 1, false, "UMD_DATA.BIN;1");
    dir_block(19, 18);
    add(19, 22, (uint32_t)sfo_n, false, "PARAM.SFO;1");
    add(19, 20, ISO_BLOCK, true, "SYSDIR");
    dir_block(20, 19);
    add(20, 23, sizeof eboot, false, "EBOOT.BIN;1");
    memcpy(img + 21 * ISO_BLOCK, umd, sizeof umd - 1);
    make_sfo(img + 22 * ISO_BLOCK);
    for (size_t i = 0; i < sizeof eboot; i++) eboot[i] = (uint8_t)(i * 7 + 3);
    memcpy(eboot, "~PSP", 4);
    memcpy(img + 23 * ISO_BLOCK, eboot, sizeof eboot);
}

static int nfiles;
static bool count_files(const char *path, const iso_entry *e, void *user)
{
    (void)e; (void)user;
    if (nfiles == 0) CHECK_STR(path, "PSP_GAME/PARAM.SFO");
    if (nfiles == 1) CHECK_STR(path, "PSP_GAME/SYSDIR/EBOOT.BIN");
    if (nfiles == 2) CHECK_STR(path, "UMD_DATA.BIN");
    nfiles++;
    return true;
}

static char eboot_hash_seen[41];
static void manifest_cb(const char *path, uint32_t size, uint32_t lba, const char *hex, void *user)
{
    (void)user;
    (void)lba;
    if (strcmp(path, "PSP_GAME/SYSDIR/EBOOT.BIN") == 0 && size == sizeof eboot) snprintf(eboot_hash_seen, sizeof eboot_hash_seen, "%s", hex);
}

static void test_iso(void)
{
    uint8_t sfo_b[512];
    size_t sfo_n = make_sfo(sfo_b);
    storage *s;
    iso_fs fs;
    iso_entry e;
    psp_disc d;
    char err[160], hex[41];
    uint8_t dg[20];

    make_iso(sfo_n);
    s = storage_memory(img, sizeof img);
    CHECK(iso_open(&fs, s));
    CHECK_STR(fs.volume_id, "TESTVOL");
    CHECK(fs.volume_blocks == BLOCKS);
    CHECK(iso_find(&fs, "PSP_GAME/SYSDIR/EBOOT.BIN", &e) && e.lba == 23 && e.size == sizeof eboot && !e.is_dir);
    CHECK(iso_find(&fs, "/psp_game/sysdir/eboot.bin", &e) && e.lba == 23);
    CHECK(iso_find(&fs, "PSP_GAME/SYSDIR", &e) && e.is_dir);
    CHECK(!iso_find(&fs, "PSP_GAME/NOPE", &e));
    CHECK(!iso_find(&fs, "UMD_DATA.BIN/X", &e));
    nfiles = 0;
    CHECK(iso_walk(&fs, count_files, NULL));
    CHECK(nfiles == 3);
    storage_close(s);

    /* not an ISO: no CD001 */
    s = storage_memory(img, 16 * ISO_BLOCK + 100);
    CHECK(!iso_open(&fs, s));
    storage_close(s);

    /* the disc layer on a real file */
    CHECK(write_file("test_disc.iso", img, sizeof img));
    CHECK(psp_disc_open(&d, "test_disc.iso", err, sizeof err));
    CHECK_STR(d.disc_id, "TEST00001");
    CHECK_STR(d.disc_version, "1.02");
    CHECK_STR(d.umd_data, "TEST-00001");
    sha1(eboot, sizeof eboot, dg);
    sha1_hex(dg, hex);
    CHECK_STR(d.eboot_sha1, hex);
    CHECK(d.ver == NULL && d.same_id == NULL);
    {
        psp_verify_result r;
        CHECK(!psp_disc_verify(&d, NULL, NULL, &r));   /* unrecognised: nothing to verify against */
    }
    eboot_hash_seen[0] = 0;
    CHECK(psp_disc_manifest(&d, manifest_cb, NULL));
    CHECK_STR(eboot_hash_seen, hex);
    CHECK(psp_disc_extract(&d, "test_extract", NULL, NULL));
    psp_disc_close(&d);
    {
        char p[RW_PATH_MAX];
        uint8_t back[sizeof eboot];
        FILE *f;
        fs_join(p, "test_extract", "PSP_GAME");
        fs_join(p, p, "SYSDIR");
        fs_join(p, p, "EBOOT.BIN");
        f = fopen(p, "rb");
        CHECK(f && fread(back, 1, sizeof back, f) == sizeof back && memcmp(back, eboot, sizeof eboot) == 0);
        if (f) fclose(f);
    }

    /* cut short: EBOOT.BIN runs past the end of the file */
    CHECK(write_file("test_short.iso", img, 23 * ISO_BLOCK + 100));
    CHECK(!psp_disc_open(&d, "test_short.iso", err, sizeof err));
    {
        dump_kind k;
        CHECK(write_file("test_chd.chd", "MComprHD\0\0\0\x7c", 12));
        CHECK(psp_disc_sniff("test_chd.chd", &k) && k == DUMP_CHD);
        CHECK(write_file("test_junk.iso", "hello", 5));
        CHECK(!psp_disc_sniff("test_junk.iso", &k));
    }
}

/* A folder of the disc's files (test_iso's extract) read as an ISO 9660 image. */
#define EXT "test_extract"
static void test_folder(void)
{
    const char *ext = EXT;
    psp_disc d;
    iso_fs fs = {0};
    iso_entry e;
    storage *s, *f;
    char err[160], hex[41];
    uint8_t dg[20], back[sizeof eboot];
    dump_kind k;

    /* what a decryption tool leaves next to the files, and a hidden file: neither is on the disc */
    CHECK(write_file(EXT SEP "PSP_GAME" SEP "SYSDIR" SEP "EBOOT.BIN.dec", "" "ELF and the rest", 16));
    CHECK(write_file(EXT SEP ".hidden", "x", 1));

    CHECK(disc_folder_sniff(ext));
    CHECK(!disc_folder_sniff(EXT SEP "PSP_GAME"));
    CHECK(psp_disc_sniff(ext, &k) && k == DUMP_FOLDER);
    CHECK(psp_disc_open(&d, ext, err, sizeof err));
    CHECK(d.kind == DUMP_FOLDER);
    CHECK_STR(d.disc_id, "TEST00001");
    CHECK_STR(d.umd_data, "TEST-00001");
    sha1(eboot, sizeof eboot, dg);
    sha1_hex(dg, hex);
    CHECK_STR(d.eboot_sha1, hex);
    nfiles = 0;
    CHECK(iso_walk(&d.fs, count_files, NULL));   /* the same 3 files, in disc order */
    CHECK(nfiles == 3);
    psp_disc_close(&d);

    /* in order: the files come after the directories */
    s = disc_folder_open(ext, NULL, 0, err, sizeof err);
    CHECK(s && iso_open(&fs, s));
    CHECK(fs.volume_blocks * (uint64_t)ISO_BLOCK == s->size);
    CHECK(iso_find(&fs, "psp_game/sysdir/eboot.bin", &e) && e.size == sizeof eboot && e.lba >= 18);
    f = iso_file(&fs, &e);
    CHECK(f && storage_read(f, 0, back, sizeof back) && memcmp(back, eboot, sizeof back) == 0);
    storage_close(f);
    CHECK(!iso_find(&fs, "PSP_GAME/SYSDIR/EBOOT.BIN.dec", &e));
    storage_close(s);

    /* with a version's layout: each file at its sector, raw sectors read the same bytes */
    {
        static const rw_file_hash layout[] = {
            {"PSP_GAME/SYSDIR/EBOOT.BIN", sizeof eboot, "", 100},
            {"UMD_DATA.BIN", 0, "", 120},
            {"PSP_GAME/PARAM.SFO", 0, "", 110},
        };
        s = disc_folder_open(ext, layout, 3, err, sizeof err);
        CHECK(s && iso_open(&fs, s));
        CHECK(iso_find(&fs, "PSP_GAME/SYSDIR/EBOOT.BIN", &e) && e.lba == 100);
        CHECK(storage_read(s, 100 * (uint64_t)ISO_BLOCK, back, sizeof back) && memcmp(back, eboot, sizeof back) == 0);
        CHECK(iso_find(&fs, "PSP_GAME/PARAM.SFO", &e) && e.lba == 110);
        CHECK(iso_find(&fs, "UMD_DATA.BIN", &e) && e.lba == 120);
        CHECK(fs.volume_blocks == 121);
        {
            uint8_t z[ISO_BLOCK], zero[ISO_BLOCK] = {0};   /* between files: zeros */
            CHECK(storage_read(s, 90 * (uint64_t)ISO_BLOCK, z, sizeof z) && memcmp(z, zero, sizeof z) == 0);
        }
        CHECK(!storage_read(s, s->size - 1, back, 2));   /* past the end */
        storage_close(s);
    }
    /* a layout that overlaps the directories is ignored */
    {
        static const rw_file_hash bad[] = {{"UMD_DATA.BIN", 0, "", 5}};
        s = disc_folder_open(ext, bad, 1, err, sizeof err);
        CHECK(s && iso_open(&fs, s));
        CHECK(iso_find(&fs, "UMD_DATA.BIN", &e) && e.lba != 5);
        storage_close(s);
    }
    CHECK(!disc_folder_open("test_no_such_folder", NULL, 0, err, sizeof err));
}

/* A hand-built PRX: ELF header, one program header whose p_paddr points at the module info. */
static void test_elf(void)
{
    uint8_t e[136];
    psp_elf_info info;
    char err[128], hex[41];
    uint8_t dg[20];
    library lib;
    memset(e, 0, sizeof e);
    memcpy(e, "\x7f" "ELF", 4);
    e[4] = 1; e[5] = 1; e[6] = 1;
    put16(e + 16, PSP_ELF_PRX);
    put16(e + 18, 8);                 /* EM_MIPS */
    put32(e + 20, 1);
    put32(e + 24, 0x1234);            /* entry */
    put32(e + 28, 52);                /* phoff */
    put16(e + 40, 52);
    put16(e + 42, 32);
    put16(e + 44, 1);
    put32(e + 52, 1);                 /* PT_LOAD */
    put32(e + 52 + 12, 84);           /* p_paddr: the module info's file offset */
    put16(e + 84, 0);
    put16(e + 86, 0x0101);
    memcpy(e + 88, "TEST-MODULE", 11);
    CHECK(psp_elf_parse(e, sizeof e, &info, err, sizeof err));
    CHECK(info.type == PSP_ELF_PRX && info.entry == 0x1234 && info.phnum == 1);
    CHECK_STR(info.module_name, "TEST-MODULE");
    CHECK(info.mod_version == 0x0101);
    sha1(e, sizeof e, dg);
    sha1_hex(dg, hex);
    CHECK_STR(info.sha1, hex);
    CHECK(!psp_elf_parse(e, 40, &info, err, sizeof err));            /* too short */
    put32(e + 52 + 12, 120);                                          /* module info past the end */
    CHECK(!psp_elf_parse(e, sizeof e, &info, err, sizeof err));
    put32(e + 52 + 12, 84);
    put16(e + 18, 40);                                                /* not MIPS */
    CHECK(!psp_elf_parse(e, sizeof e, &info, err, sizeof err));
    put16(e + 18, 8);

    /* the library finds both kinds of file by content, under any name, in subfolders */
    CHECK(fs_mkdirs("test_lib" SEP "sub"));
    CHECK(write_file("test_lib" SEP "sub" SEP "anything.dec", e, sizeof e));
    CHECK(write_file("test_lib" SEP "game.iso", img, sizeof img));
    CHECK(write_file("test_lib" SEP "notes.txt", "hello", 5));
    library_scan(&lib, "test_lib", NULL, NULL);
    CHECK(lib.dumps == 1 && lib.elfs == 1);
    CHECK(lib.n == 0);   /* neither is a known version */
}

/* A storage read ahead gives the same bytes as the one under it, in any order, to its last byte; a
   range past the end or one the parent can't read fails, and the rest still reads. */
typedef struct { storage s; storage *data; uint64_t bad; } broken_storage;

static bool broken_read(storage *s, uint64_t off, void *buf, size_t n)
{
    broken_storage *b = (broken_storage *)s;
    return !(off <= b->bad && b->bad < off + n) && storage_read(b->data, off, buf, n);
}

static void broken_close(storage *s) { storage_close(((broken_storage *)s)->data); }

static void test_ahead(void)
{
    size_t size = (9u << 20) + 12345, done = 0;   /* more than is kept, and not whole blocks */
    uint8_t *data = malloc(size), *buf = malloc(1u << 20);
    broken_storage bs;
    storage *s;
    uint32_t r = 1;
    CHECK(data && buf);
    if (!data || !buf) { free(data); free(buf); return; }
    for (size_t i = 0; i < size; i++) { r = r * 1664525u + 1013904223u; data[i] = (uint8_t)(r >> 24); }
    s = storage_ahead(storage_memory(data, size));
    CHECK(s && s->size == size);
    while (done < size) {   /* in order, in the game's 192 KiB pieces */
        size_t n = size - done < 196608 ? size - done : 196608;
        CHECK(storage_read(s, done, buf, n) && memcmp(buf, data + done, n) == 0);
        done += n;
    }
    for (int i = 0; i < 2000; i++) {
        size_t off, n;
        r = r * 1664525u + 1013904223u; off = (size_t)(r >> 4) % size;
        r = r * 1664525u + 1013904223u; n = (size_t)(r >> 8) % (i % 50 ? 9000 : 1u << 20);
        if (n > size - off) n = size - off;
        CHECK(storage_read(s, off, buf, n) && memcmp(buf, data + off, n) == 0);
    }
    CHECK(!storage_read(s, size - 10, buf, 11));
    storage_close(s);

    memset(&bs, 0, sizeof bs);
    bs.s.size = size;
    bs.s.read = broken_read;
    bs.s.close = broken_close;
    bs.data = storage_memory(data, size);
    bs.bad = 1000000;
    s = storage_ahead(&bs.s);
    CHECK(storage_read(s, 900000, buf, 10000) && memcmp(buf, data + 900000, 10000) == 0);   /* (the block after is the bad one) */
    CHECK(!storage_read(s, 999000, buf, 2000));
    CHECK(storage_read(s, 2000000, buf, 500000) && memcmp(buf, data + 2000000, 500000) == 0);
    storage_close(s);
    free(data);
    free(buf);
}

int main(void)
{
    test_sha1();
    test_sfo();
    test_iso();
    test_folder();
    test_ahead();
    test_elf();
    TEST_DONE();
}
