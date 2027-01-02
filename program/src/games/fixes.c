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

/* A fix to code that every version has word for word, found by looking for it: the run must be there
   exactly once. No addresses, so it also reaches a version whose dump wasn't at hand. */
#define CODE_WORDS 21
typedef struct {
    const char *what;
    uint32_t code[CODE_WORDS];
    struct { int at; uint32_t to; } put[2];
} code_fix;

/* The gap in an opening text box (Europe 0x08935898; seen in the inn of Kaipo, 2027-01-02). A box grows
   for eight vblanks, by t from 0 to 1. Its frame's sides are h t high (h + 0x104 of the box object at
   s0), its blue fill (h + 6) t: at t = 1 the fill reaches 6 rows under the frame's bottom edge, but at
   t = 0.5 only 3, and up to 3 rows of the scene show between the two. A PSP draws it so too: the
   numbers are the game's. The fix keeps the 6 rows whatever t is, h t + 6: "add the margin, then
   multiply by t" becomes "multiply by t, then add the margin", in the same two instructions. An open
   box doesn't change. */
static const code_fix code_fixes[] = {
    {"an opening text box's fill reaches its frame",
     {0x460D6442u, 0xC61300B4u, 0xC60000F0u, 0xC60200CCu /* the margin, f2 */, 0x460D7B42u, 0x3C054120u, 0x46108C01u,
      0xC60100C8u, 0xC6030104u /* t, f3 */, 0x46126B41u, 0x46107381u, 0x44858800u,
      0x46027BC0u /* add.s f15, f15, f2 */, 0x460D9C81u, 0x46110400u, 0xE48E0060u, 0xE494006Cu, 0x46016300u,
      0xE4920064u, 0x46037B42u /* mul.s f13, f15, f3 */, 0xE4900068u},
     {{12, 0x46037BC2u /* mul.s f15, f15, f3 */}, {19, 0x46027B40u /* add.s f13, f15, f2 */}}},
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

/* The only place in lo..hi that holds the fix's code; 0 if there is none, or more than one. */
static uint32_t find_code(alg_cpu *c, const code_fix *f, uint32_t lo, uint32_t hi)
{
    uint32_t found = 0;
    for (uint32_t a = (lo + 3u) & ~3u; a + 4u * CODE_WORDS <= hi; a += 4) {
        uint32_t w;
        int k = 0;
        while (k < CODE_WORDS && word_at(c, a + 4u * (uint32_t)k, &w) && w == f->code[k]) k++;
        if (k < CODE_WORDS) continue;
        if (found) return 0;
        found = a;
    }
    return found;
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
    for (size_t i = 0; i < sizeof code_fixes / sizeof code_fixes[0]; i++) {
        const code_fix *f = &code_fixes[i];
        uint32_t at = find_code(c, f, lo, hi);
        if (!at) {
            LOGD(SUB_MACHINE, "game fix not applied (its place isn't in this program): %s", f->what);
            continue;
        }
        for (size_t k = 0; k < sizeof f->put / sizeof f->put[0]; k++) alg_wr32(c, at + 4u * (uint32_t)f->put[k].at, f->put[k].to);
        LOGI(SUB_MACHINE, "game fix at %08X: %s", at, f->what);
        n++;
    }
    return n;
}
