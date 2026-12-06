/* The save-data utility (machine/hle_savedata.c) on hand-built SceUtilitySavedataParam blocks
   (layout from the public PSPSDK header psputility_savedata.h): save, list, files, sizes, read,
   the list modes' slot choice, write, erase, delete, and the "no data" answers. No game data. */
#include "test.h"

#include "core/fs.h"
#include "machine/hle.h"

#define PARAMS 0x08900000u
#define BUF 0x08910000u
#define LIST 0x08920000u
#define OUT 0x08930000u

static psp *p;

static void put_str(uint32_t a, const char *s) { memcpy(psp_ptr(p, a, (uint32_t)strlen(s) + 1), s, strlen(s) + 1); }

static void params(uint32_t mode, const char *save, const char *file)
{
    memset(psp_ptr(p, PARAMS, 0x600), 0, 0x600);
    psp_w32(p, PARAMS, 0x600);
    psp_w32(p, PARAMS + 0x30, mode);
    put_str(PARAMS + 0x3C, "TEST00001");
    put_str(PARAMS + 0x4C, save);
    put_str(PARAMS + 0x64, file);
    psp_w32(p, PARAMS + 0x74, BUF);
    psp_w32(p, PARAMS + 0x78, 0x1000);
}

static uint32_t run(void) { return savedata_run(p, PARAMS); }

int main(void)
{
    char ms[RW_PATH_MAX], path[RW_PATH_MAX], text[64];
    uint8_t *buf;
    p = psp_create();
    if (!p || !fs_exe_dir(ms) || !fs_join(path, ms, "test_savedata_ms")) return 1;
    snprintf(p->ms_root, sizeof p->ms_root, "%s", path);
    buf = psp_ptr(p, BUF, 0x1000);

    /* nothing saved yet */
    params(12, "Slot1", "");
    CHECK(run() == 0x80110327u);                       /* files: no data folder */
    params(2, "Slot1", "DATA.BIN");
    CHECK(run() == 0x80110307u);                       /* load: no data */
    params(8, "", "");
    psp_w32(p, PARAMS + 0x5D4, OUT);
    put_str(OUT, "TEST00001");
    put_str(OUT + 16, "Slot1");
    CHECK(run() == 0x801103C6u);                       /* sizes: no data */

    /* a save with texts and a key (a secure file) */
    params(3, "Slot1", "DATA.BIN");
    for (int i = 0; i < 300; i++) buf[i] = (uint8_t)i;
    psp_w32(p, PARAMS + 0x7C, 300);
    put_str(PARAMS + 0x80, "Test Game");
    put_str(PARAMS + 0x100, "Slot one");
    put_str(PARAMS + 0x180, "Level 5");
    psp_w8(p, PARAMS + 0x5DC, 1);
    CHECK(run() == 0);
    fs_join(path, p->ms_root, "PSP/SAVEDATA/TEST00001Slot1/DATA.BIN");
    CHECK(fs_size(path) == 300);
    fs_join(path, p->ms_root, "PSP/SAVEDATA/TEST00001Slot1/PARAM.SFO");
    CHECK(fs_size(path) > 0);
    CHECK(fs_mtime(path) == 1767225600);                /* the machine's clock: 2026-01-01 */

    /* files: DATA.BIN secure, PARAM.SFO system */
    params(12, "Slot1", "");
    psp_w32(p, PARAMS + 0x5F8, OUT);
    psp_w32(p, OUT, 10); psp_w32(p, OUT + 4, 10); psp_w32(p, OUT + 8, 10);
    psp_w32(p, OUT + 24, OUT + 0x100); psp_w32(p, OUT + 28, OUT + 0x1000); psp_w32(p, OUT + 32, OUT + 0x2000);
    CHECK(run() == 0);
    CHECK(psp_r32(p, OUT + 12) == 1 && psp_r32(p, OUT + 16) == 0 && psp_r32(p, OUT + 20) == 1);
    psp_str(p, OUT + 0x100 + 64, text, sizeof text);
    CHECK_STR(text, "DATA.BIN");
    CHECK(psp_r32(p, OUT + 0x100 + 8) == 300);
    CHECK(psp_r32(p, OUT + 0x100 + 16) == (2026u | 1u << 16));   /* modified 2026-01-01 */
    psp_str(p, OUT + 0x2000 + 64, text, sizeof text);
    CHECK_STR(text, "PARAM.SFO");

    /* load: the data and the texts come back */
    params(2, "Slot1", "DATA.BIN");
    memset(buf, 0, 0x1000);
    CHECK(run() == 0);
    CHECK(psp_r32(p, PARAMS + 0x7C) == 300 && buf[299] == (299 & 0xFF) && buf[1] == 1);
    psp_str(p, PARAMS + 0x100, text, sizeof text);
    CHECK_STR(text, "Slot one");
    psp_str(p, PARAMS + 0x180, text, sizeof text);
    CHECK_STR(text, "Level 5");

    /* sizes now find it */
    params(8, "", "");
    psp_w32(p, PARAMS + 0x5D4, OUT);
    put_str(OUT, "TEST00001");
    put_str(OUT + 16, "Slot1");
    CHECK(run() == 0 && psp_r32(p, OUT + 36) >= 2);

    /* list: "<>" matches every save of the game */
    params(11, "<>", "");
    psp_w32(p, PARAMS + 0x5F4, OUT);
    psp_w32(p, OUT, 8);
    psp_w32(p, OUT + 8, OUT + 0x100);
    CHECK(run() == 0 && psp_r32(p, OUT + 4) == 1);
    psp_str(p, OUT + 0x100 + 52, text, sizeof text);
    CHECK_STR(text, "Slot1");

    /* the list modes: a save goes to the first empty slot, a load takes one with data */
    put_str(LIST, "Slot0"); put_str(LIST + 20, "Slot1"); put_str(LIST + 40, "Slot2"); psp_w8(p, LIST + 60, 0);
    params(5, "", "DATA.BIN");
    psp_w32(p, PARAMS + 0x60, LIST);
    psp_w32(p, PARAMS + 0x5C8, 7);                     /* focus: first empty */
    psp_w32(p, PARAMS + 0x7C, 10);
    CHECK(run() == 0);
    psp_str(p, PARAMS + 0x4C, text, sizeof text);
    CHECK_STR(text, "Slot0");
    params(4, "", "DATA.BIN");
    psp_w32(p, PARAMS + 0x60, LIST);
    psp_w32(p, PARAMS + 0x5C8, 1);                     /* first in the list: Slot0, which has data */
    CHECK(run() == 0 && psp_r32(p, PARAMS + 0x7C) == 10);

    /* data modes: write keeps the texts, read, erase, then a missing file */
    params(18, "Slot1", "MORE.BIN");
    psp_w32(p, PARAMS + 0x7C, 5);
    CHECK(run() == 0);
    params(16, "Slot1", "MORE.BIN");
    CHECK(run() == 0 && psp_r32(p, PARAMS + 0x7C) == 5);
    psp_str(p, PARAMS + 0x100, text, sizeof text);
    CHECK_STR(text, "Slot one");
    params(20, "Slot1", "MORE.BIN");
    CHECK(run() == 0);
    params(16, "Slot1", "MORE.BIN");
    CHECK(run() == 0x80110328u);
    params(18, "Nothing", "MORE.BIN");
    CHECK(run() == 0x80110327u);

    /* delete */
    params(10, "Slot1", "");
    CHECK(run() == 0);
    params(10, "Slot1", "");
    CHECK(run() == 0x80110347u);
    params(10, "Slot0", "");
    CHECK(run() == 0);
    fs_join(path, p->ms_root, "PSP/SAVEDATA");
    fs_rmdir(path);
    fs_join(path, p->ms_root, "PSP");
    fs_rmdir(path);
    fs_rmdir(p->ms_root);
    CHECK(!fs_is_dir(p->ms_root));
    psp_destroy(p);
    TEST_DONE();
}
