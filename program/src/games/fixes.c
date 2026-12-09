#include "games/fixes.h"

#include "core/log.h"
#include "cpu/allegrex_ops.h"

#include <stdlib.h>

typedef struct {
    int32_t off;     /* from the word that changes */
    uint32_t word;   /* what is expected there */
} fix_word;

/* One place in one version: every expected word must be there, or nothing is changed. */
typedef struct {
    uint32_t at;
    fix_word expect[9];
    uint32_t to;     /* the new word at off 0 */
} fix_site;

typedef struct {
    const char *what;
    fix_site sites[3];   /* at most one per version applies */
} fix;

/* The save screen's "error 0x80110327" and "Save data failed to load". The save machine (state
   table US 0x08A6A478) asks for the files of the system data and of the slot of the game being
   played; a file missing from the answer gets status 6 ("no data"). Its state 2 sends any slot
   status but 0 or 1 to state 0x11, which hands the status to the save menu (08921B54) and ends;
   the menu (US +19E0D4) jumps on status - 1 through a table (US 0x08A7BE68): status 6 shows the
   code and then "Save data failed to load", status 1 goes on to the save screen. So the message
   came every time the save screen opened before that slot's folder existed (a new Memory Stick,
   or one with only the system data); a PSP shows it too. The fix points status 6 in the menu's
   table at status 1's branch: a slot with no data is no error when saving. (Recording the missing
   slot as status 0 instead restarts the machine, which then asks again forever.) */
static const fix fixes[] = {
    {"saving when the slot has no data yet is no error",
     {{0x08A7BE7Cu,   /* USA: the table's entry for status 6 (the whole table checked) */
       {{-0x14, 0x089A218Cu}, {-0x10, 0x089A2194u}, {-0x0C, 0x089A2108u}, {-0x08, 0x089A2108u}, {-0x04, 0x089A2104u},
        {0, 0x089A2108u}, {0x04, 0x089A2108u}, {0x08, 0x089A2108u}, {0x0C, 0x089A2108u}},
       0x089A218Cu},
      {0x08A7BE6Cu,   /* Europe */
       {{-0x14, 0x089A2188u}, {-0x10, 0x089A2190u}, {-0x0C, 0x089A2104u}, {-0x08, 0x089A2104u}, {-0x04, 0x089A2100u},
        {0, 0x089A2104u}, {0x04, 0x089A2104u}, {0x08, 0x089A2104u}, {0x0C, 0x089A2104u}},
       0x089A2188u},
      {0x08A7BF8Cu,   /* Japan */
       {{-0x14, 0x089A22C8u}, {-0x10, 0x089A22D0u}, {-0x0C, 0x089A2244u}, {-0x08, 0x089A2244u}, {-0x04, 0x089A2240u},
        {0, 0x089A2244u}, {0x04, 0x089A2244u}, {0x08, 0x089A2244u}, {0x0C, 0x089A2244u}},
       0x089A22C8u}}},
    /* The bestiary from Final Fantasy IV's title menu: "error 0x80110327" and "Save data cannot be read.
       Returning to the title screen" until a game was saved. It asks for the system data and the first
       slot's files (ULUS10560FFIV/PLAYDATA.4); with no slot yet, the answer 0x80110327 makes status 6
       (the result handler's table, US 0x08A6EDA0), and the bestiary (US +17DD24) jumps on status - 1
       through its own table (US 0x08A759F0): status 1 carries on, every other status shows the code and
       goes back to the title. The fix points status 6 at status 1's branch: the bestiary then opens
       empty ("????????" for every monster, 0% slain), which is what a game without a save has seen
       (2026-12-09). */
    {"the bestiary opens with no game saved yet",
     {{0x08A75A04u,   /* USA: the table's entry for status 6 (the whole table checked) */
       {{-0x14, 0x08981DC4u}, {-0x10, 0x08981DCCu}, {-0x0C, 0x08981D54u}, {-0x08, 0x08981D54u}, {-0x04, 0x08981D54u},
        {0, 0x08981D54u}, {0x04, 0x08981D54u}, {0x08, 0x08981D54u}, {0x0C, 0x08981D54u}},
       0x08981DC4u},
      {0x08A759F4u,   /* Europe */
       {{-0x14, 0x08981DC4u}, {-0x10, 0x08981DCCu}, {-0x0C, 0x08981D54u}, {-0x08, 0x08981D54u}, {-0x04, 0x08981D54u},
        {0, 0x08981D54u}, {0x04, 0x08981D54u}, {0x08, 0x08981D54u}, {0x0C, 0x08981D54u}},
       0x08981DC4u},
      {0x08A75B14u,   /* Japan */
       {{-0x14, 0x08981F00u}, {-0x10, 0x08981F08u}, {-0x0C, 0x08981E90u}, {-0x08, 0x08981E90u}, {-0x04, 0x08981E90u},
        {0, 0x08981E90u}, {0x04, 0x08981E90u}, {0x08, 0x08981E90u}, {0x0C, 0x08981E90u}},
       0x08981F00u}}},
};

static bool word_at(alg_cpu *c, uint32_t a, uint32_t *w)
{
    const uint8_t *pg = c->page[(a & 0x1FFFFFFFu) >> ALG_PAGE_BITS];
    if (!pg) return false;
    *w = (uint32_t)pg[a & 0xFFFFu] | (uint32_t)pg[(a + 1) & 0xFFFFu] << 8 | (uint32_t)pg[(a + 2) & 0xFFFFu] << 16 |
         (uint32_t)pg[(a + 3) & 0xFFFFu] << 24;
    return true;
}

static bool matches(alg_cpu *c, const fix_site *s, uint32_t lo, uint32_t hi)
{
    for (size_t k = 0; k < sizeof s->expect / sizeof s->expect[0]; k++) {
        uint32_t w, x = s->at + (uint32_t)s->expect[k].off;
        if (!s->expect[k].word) continue;
        if (x < lo || x + 4 > hi || !word_at(c, x, &w) || w != s->expect[k].word) return false;
    }
    return true;
}

int fixes_apply(alg_cpu *c, uint32_t lo, uint32_t hi)
{
    const char *off = getenv("RW_NO_FIXES");
    int n = 0;
    if (off && off[0] && off[0] != '0') {
        LOGI(SUB_MACHINE, "game fixes: none (RW_NO_FIXES)");
        return 0;
    }
    for (size_t i = 0; i < sizeof fixes / sizeof fixes[0]; i++) {
        const fix *f = &fixes[i];
        bool done = false;
        for (size_t v = 0; v < sizeof f->sites / sizeof f->sites[0] && f->sites[v].at && !done; v++) {
            const fix_site *s = &f->sites[v];
            if (!matches(c, s, lo, hi)) continue;
            alg_wr32(c, s->at, s->to);
            LOGI(SUB_MACHINE, "game fix at %08X: %s", s->at, f->what);
            done = true;
            n++;
        }
        if (!done) LOGD(SUB_MACHINE, "game fix not applied (its place isn't in this program): %s", f->what);
    }
    return n;
}
