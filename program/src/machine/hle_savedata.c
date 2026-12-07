/* sceUtilitySavedata: the system's save-data utility, as the game asks for it. The parameter block
   is SceUtilitySavedataParam from the public PSPSDK (psputility_savedata.h): the dialog header
   (0x30 bytes, result at 0x1C), then mode 0x30, gameName 0x3C, saveName 0x4C, saveNameList 0x60,
   fileName 0x64, dataBuf 0x74, dataBufSize 0x78, dataSize 0x7C, the SFO texts 0x80 (title 0x80,
   savedataTitle 0x80, detail 0x400, parental level), icon0/icon1/pic1/snd0 file data 0x584 (buf,
   bufSize, size, unused), newData 0x5C4, focus 0x5C8, msFree 0x5D0, msData 0x5D4, utilityData
   0x5D8, key 0x5DC, secureVersion 0x5EC, idList 0x5F4, fileList 0x5F8, sizeInfo 0x5FC (0x600 in
   all). The mode numbers are that header's PspUtilitySavedataMode.

   A save is the folder ms0:/PSP/SAVEDATA/<gameName><saveName>/ (the memory stick is
   <data>/memstick): the game's file unencrypted, the icons it gives, and a PARAM.SFO with the
   texts. Its times are the machine's clock (the same as sceRtc), so runs repeat exactly.

   Result codes: the SDK header has none; the ranges and what each means come from how the game
   sorts them (US +11E500, a jump table at 0x08A6EDA0 for 0x80110321-29): 0x80110301-02, 0x80110321-22,
   0x801103C1-C2 its status 5, "no memory stick"; 0x80110306, 0x80110326, 0x801103C6 status 9, "broken";
   0x80110307, 0x80110327, 0x80110329, 0x801103C7 status 6, "no data"; 0x80110323 status 7 (not
   enough space), 0x80110324 status 4, the rest status 3; a result of 0 is status 1. Which of them
   each mode returns follows the family it belongs to: loads 0x803xx-07, deletes 0x8034x, sizes
   0x803Cx, and the data modes (list, files, read, write ...) 0x8032x. A data folder that isn't there
   is 0x80110327 ("no save data was found"): the only answer with which the game takes a missing
   system folder for a first run ("System data could not be read", then it makes the data);
   0x80110323-25 and 28 each end in "Save data failed to load/save". 0x80110326 on a FILES query is
   a broken save: the game offers to erase it and the save fails.

   The list modes (LISTLOAD, LISTSAVE, LISTDELETE) are dialogs where the player picks a slot; they
   are answered without a picture for now: the slot the focus field points at (newest, first empty,
   first with data ...). */
#include "machine/hle.h"

#include "core/fs.h"

#include <stdio.h>
#include <stdlib.h>

enum {
    SD_AUTOLOAD, SD_AUTOSAVE, SD_LOAD, SD_SAVE, SD_LISTLOAD, SD_LISTSAVE, SD_LISTDELETE, SD_LISTALLDELETE,
    SD_SIZES, SD_AUTODELETE, SD_DELETE, SD_LIST, SD_FILES, SD_MAKEDATASECURE, SD_MAKEDATA, SD_READDATASECURE,
    SD_READDATA, SD_WRITEDATASECURE, SD_WRITEDATA, SD_ERASESECURE, SD_ERASE, SD_DELETEDATA, SD_GETSIZE,
};

enum {   /* PspUtilitySavedataFocus */
    FOCUS_UNKNOWN, FOCUS_FIRSTLIST, FOCUS_LASTLIST, FOCUS_LATEST, FOCUS_OLDEST, FOCUS_FIRSTDATA, FOCUS_LASTDATA,
    FOCUS_FIRSTEMPTY, FOCUS_LASTEMPTY,
};

#define SD_OK 0u
#define SD_LOAD_NO_DATA 0x80110307u
#define SD_LOAD_BROKEN 0x80110306u
#define SD_RW_NO_DATA 0x80110327u
#define SD_RW_FILE_NOT_FOUND 0x80110328u
#define SD_DELETE_NO_DATA 0x80110347u
#define SD_SIZES_NO_DATA 0x801103C6u

#define P_MODE 0x30
#define P_GAME 0x3C
#define P_SAVE 0x4C
#define P_LIST 0x60
#define P_FILE 0x64
#define P_BUF 0x74
#define P_BUFSIZE 0x78
#define P_DATASIZE 0x7C
#define P_TITLE 0x80
#define P_SAVETITLE 0x100
#define P_DETAIL 0x180
#define P_PARENTAL 0x580
#define P_ICON0 0x584
#define P_FOCUS 0x5C8
#define P_MSFREE 0x5D0
#define P_MSDATA 0x5D4
#define P_UTILDATA 0x5D8
#define P_KEY 0x5DC
#define P_IDLIST 0x5F4
#define P_FILELIST 0x5F8
#define P_SIZEINFO 0x5FC

#define CLUSTER 32768u
#define FREE_CLUSTERS 32768u        /* a 1 GiB memory stick, nearly empty */
#define FILE_LIST_ENTRIES 99        /* PARAM.SFO SAVEDATA_FILE_LIST: 99 x (name 13, hash 16, pad 3) */

static const char *const SYSTEM_FILES[] = {"PARAM.SFO", "ICON0.PNG", "ICON1.PMF", "PIC1.PNG", "SND0.AT3"};

typedef struct {
    psp *p;
    uint32_t a, size, mode;
    char game[16], save[24], file[16];
    char dir[RW_PATH_MAX];
} sd;

/* ---- time: the machine's clock, 2026-01-01 00:00:00 UTC plus the run's time (as sceRtc) ---- */

#define CLOCK_EPOCH 1767225600   /* 2026-01-01 00:00:00 UTC */

static int64_t now_unix(const psp *p) { return CLOCK_EPOCH + (int64_t)(k_now_us(p) / 1000000u); }

/* ScePspDateTime: year, month, day, hour, minute, second (u16), microsecond (u32). Days to a civil
   date: the proleptic Gregorian calendar in 400-year eras. */
static void put_time(psp *p, uint32_t a, int64_t t)
{
    int64_t days = t >= 0 ? t / 86400 : (t - 86399) / 86400, s = t - days * 86400;
    int64_t z = days + 719468, era = (z >= 0 ? z : z - 146096) / 146097;
    int64_t doe = z - era * 146097, yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t y = yoe + era * 400, doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    int64_t d = doy - (153 * mp + 2) / 5 + 1, m = mp < 10 ? mp + 3 : mp - 9;
    if (m <= 2) y++;
    psp_w16(p, a, (uint32_t)y);
    psp_w16(p, a + 2, (uint32_t)m);
    psp_w16(p, a + 4, (uint32_t)d);
    psp_w16(p, a + 6, (uint32_t)(s / 3600));
    psp_w16(p, a + 8, (uint32_t)(s / 60 % 60));
    psp_w16(p, a + 10, (uint32_t)(s % 60));
    psp_w32(p, a + 12, 0);
}

/* ---- the folders ---- */

static bool save_dir(const psp *p, const char *game, const char *save, char *out)
{
    char rel[64];
    if (!p->ms_root[0]) return false;
    snprintf(rel, sizeof rel, "PSP/SAVEDATA/%s%s", game, save);
    return fs_join(out, p->ms_root, rel);
}

static bool in_dir(const char *dir, const char *name, char *out)
{
    return name[0] && !strchr(name, '/') && !strchr(name, '\\') && strcmp(name, "..") != 0 && fs_join(out, dir, name);
}

static bool write_file(const char *path, const uint8_t *data, uint32_t n, int64_t t)
{
    FILE *f = fs_open(path, "wb");
    bool ok;
    if (!f) return false;
    ok = (!n || fwrite(data, 1, n, f) == n);
    ok = fclose(f) == 0 && ok;
    if (ok) fs_set_mtime(path, t);
    return ok;
}

static uint8_t *read_file(const char *path, uint32_t *n)
{
    int64_t size = fs_size(path);
    uint8_t *b;
    FILE *f;
    if (size < 0 || size > (64 << 20) || !(f = fs_open(path, "rb"))) return NULL;
    b = malloc((size_t)size + 1);
    if (b && size && fread(b, 1, (size_t)size, f) != (size_t)size) { free(b); b = NULL; }
    fclose(f);
    *n = (uint32_t)size;
    return b;
}

/* ---- PARAM.SFO (layout in PCUP/knowledge/psp.md): the texts, the folder, the secure files ---- */

typedef struct {
    char title[0x80], savetitle[0x80], detail[0x400], directory[64];
    uint32_t parental;
    char secure[FILE_LIST_ENTRIES][13];
} sfo_save;

static void sfo_write(const char *path, const sfo_save *s, int64_t t)
{
    static const struct { const char *key; uint16_t fmt; uint32_t max; } keys[] = {
        {"CATEGORY", 0x0204, 4}, {"PARENTAL_LEVEL", 0x0404, 4}, {"SAVEDATA_DETAIL", 0x0204, 0x400},
        {"SAVEDATA_DIRECTORY", 0x0204, 64}, {"SAVEDATA_FILE_LIST", 0x0004, FILE_LIST_ENTRIES * 32},
        {"SAVEDATA_PARAMS", 0x0004, 128}, {"SAVEDATA_TITLE", 0x0204, 0x80}, {"TITLE", 0x0204, 0x80},
    };
    enum { N = sizeof keys / sizeof keys[0] };
    uint8_t buf[8192];
    uint32_t koff = 20 + 16 * N, kpos = 0, dpos = 0, dstart;
    memset(buf, 0, sizeof buf);
    for (int i = 0; i < N; i++) kpos += (uint32_t)strlen(keys[i].key) + 1;
    dstart = (koff + kpos + 3) & ~3u;
    memcpy(buf, "\0PSF", 4);
    buf[4] = 1; buf[5] = 1;                                  /* version 1.1 */
    memcpy(buf + 8, &koff, 4);
    memcpy(buf + 12, &dstart, 4);
    buf[16] = N;
    kpos = 0;
    for (int i = 0; i < N; i++) {
        uint8_t *e = buf + 20 + 16 * i, *d = buf + dstart + dpos;
        uint32_t len = keys[i].max;
        const char *str = NULL;
        size_t kl = strlen(keys[i].key) + 1;
        memcpy(buf + koff + kpos, keys[i].key, kl);
        switch (i) {
        case 0: str = "MS"; break;
        case 1: memcpy(d, &s->parental, 4); break;
        case 2: str = s->detail; break;
        case 3: str = s->directory; break;
        case 4: for (int k = 0; k < FILE_LIST_ENTRIES; k++) memcpy(d + 32 * k, s->secure[k], 13); break;
        case 6: str = s->savetitle; break;
        case 7: str = s->title; break;
        default: break;
        }
        if (str) {
            size_t sl = strlen(str);
            if (sl >= keys[i].max) sl = keys[i].max - 1;
            memcpy(d, str, sl);
            len = (uint32_t)sl + 1;
        }
        e[0] = (uint8_t)kpos; e[1] = (uint8_t)(kpos >> 8);
        e[2] = (uint8_t)keys[i].fmt; e[3] = (uint8_t)(keys[i].fmt >> 8);
        memcpy(e + 4, &len, 4);
        memcpy(e + 8, &keys[i].max, 4);
        memcpy(e + 12, &dpos, 4);
        kpos += (uint32_t)kl;
        dpos += keys[i].max;
    }
    write_file(path, buf, dstart + dpos, t);
}

static uint32_t rd32le(const uint8_t *b) { return (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24; }

static bool sfo_read(const char *path, sfo_save *s)
{
    uint32_t n = 0, koff, doff, count;
    uint8_t *b = read_file(path, &n);
    memset(s, 0, sizeof *s);
    if (!b) return false;
    if (n < 20 || memcmp(b, "\0PSF", 4) != 0) { free(b); return false; }
    koff = rd32le(b + 8);
    doff = rd32le(b + 12);
    count = rd32le(b + 16);
    for (uint32_t i = 0; i < count && 20 + 16 * i + 16 <= n; i++) {
        const uint8_t *e = b + 20 + 16 * i;
        uint32_t k = koff + (e[0] | e[1] << 8), len = rd32le(e + 4), d = doff + rd32le(e + 12);
        char key[32];
        const uint8_t *v = b + d;
        char *dst = NULL;
        size_t cap = 0;
        if (k >= n || d > n || len > n - d) continue;
        snprintf(key, sizeof key, "%.*s", (int)strnlen((const char *)b + k, n - k), (const char *)b + k);
        if (!strcmp(key, "TITLE")) { dst = s->title; cap = sizeof s->title; }
        else if (!strcmp(key, "SAVEDATA_TITLE")) { dst = s->savetitle; cap = sizeof s->savetitle; }
        else if (!strcmp(key, "SAVEDATA_DETAIL")) { dst = s->detail; cap = sizeof s->detail; }
        else if (!strcmp(key, "SAVEDATA_DIRECTORY")) { dst = s->directory; cap = sizeof s->directory; }
        else if (!strcmp(key, "PARENTAL_LEVEL") && len >= 4) s->parental = rd32le(v);
        else if (!strcmp(key, "SAVEDATA_FILE_LIST"))
            for (uint32_t j = 0; j < FILE_LIST_ENTRIES && 32 * j + 13 <= len; j++) memcpy(s->secure[j], v + 32 * j, 12);
        if (dst) snprintf(dst, cap, "%.*s", (int)strnlen((const char *)v, len), (const char *)v);
    }
    free(b);
    return true;
}

static bool is_secure(const sfo_save *s, const char *name)
{
    for (int k = 0; k < FILE_LIST_ENTRIES; k++)
        if (s->secure[k][0] && strcmp(s->secure[k], name) == 0) return true;
    return false;
}

static void mark_secure(sfo_save *s, const char *name, bool secure)
{
    int empty = -1;
    for (int k = 0; k < FILE_LIST_ENTRIES; k++) {
        if (s->secure[k][0] && strcmp(s->secure[k], name) == 0) {
            if (!secure) s->secure[k][0] = 0;
            return;
        }
        if (!s->secure[k][0] && empty < 0) empty = k;
    }
    if (secure && empty >= 0) snprintf(s->secure[empty], 13, "%s", name);
}

/* ---- listing ---- */

typedef struct { char names[256][32]; int n; bool dirs; } listing;

static bool list_cb(const char *name, bool is_dir, void *user)
{
    listing *l = user;
    if (is_dir == l->dirs && l->n < 256 && strlen(name) < 32) snprintf(l->names[l->n++], 32, "%s", name);
    return true;
}

static int cmp_names(const void *a, const void *b) { return strcmp(a, b); }

static void list(const char *dir, bool dirs, listing *l)
{
    l->n = 0;
    l->dirs = dirs;
    fs_list_dir(dir, list_cb, l);
    qsort(l->names, (size_t)l->n, sizeof l->names[0], cmp_names);
}

static uint64_t folder_bytes(const char *dir, uint32_t *clusters)
{
    listing *l = malloc(sizeof *l);
    uint64_t total = 0;
    *clusters = 1;   /* the folder itself */
    if (!l) return 0;
    list(dir, false, l);
    for (int k = 0; k < l->n; k++) {
        char path[RW_PATH_MAX];
        int64_t size;
        if (fs_join(path, dir, l->names[k]) && (size = fs_size(path)) >= 0) {
            total += (uint64_t)size;
            *clusters += (uint32_t)(((uint64_t)size + CLUSTER - 1) / CLUSTER);
        }
    }
    free(l);
    return total;
}

static void kb_string(psp *p, uint32_t a, uint32_t kb)
{
    char s[8];
    if (kb >= 1024 * 1024) snprintf(s, sizeof s, "%u GB", kb / (1024u * 1024u));
    else if (kb >= 1024) snprintf(s, sizeof s, "%u MB", kb / 1024u);
    else snprintf(s, sizeof s, "%u KB", kb);
    for (int i = 0; i < 8; i++) psp_w8(p, a + (uint32_t)i, (uint8_t)s[i]);
}

/* ---- the operations ---- */

/* A pointer field of the params, 0 when the game's block is too short to have it (before FW 2.0). */
static uint32_t field(const sd *s, uint32_t off) { return off + 4 <= s->size ? psp_r32(s->p, s->a + off) : 0; }

static bool has_key(const sd *s)
{
    const uint8_t *k = s->size >= P_KEY + 16 ? psp_ptr(s->p, s->a + P_KEY, 16) : NULL;
    for (uint32_t i = 0; k && i < 16; i++)
        if (k[i]) return true;
    return false;
}

static void sfo_from_params(const sd *s, sfo_save *f)
{
    psp_str(s->p, s->a + P_TITLE, f->title, sizeof f->title);
    psp_str(s->p, s->a + P_SAVETITLE, f->savetitle, sizeof f->savetitle);
    psp_str(s->p, s->a + P_DETAIL, f->detail, sizeof f->detail);
    f->parental = psp_r32(s->p, s->a + P_PARENTAL) & 0xFF;
    snprintf(f->directory, sizeof f->directory, "%s%s", s->game, s->save);
}

/* The game's file, the icons it gives and PARAM.SFO. sfo_texts: take the texts from the params
   (a save), or keep the folder's (the data modes write only the file). */
static uint32_t write_save(sd *s, bool secure, bool sfo_texts)
{
    psp *p = s->p;
    char path[RW_PATH_MAX];
    sfo_save f;
    int64_t t = now_unix(p);
    uint32_t buf = psp_r32(p, s->a + P_BUF), n = psp_r32(p, s->a + P_DATASIZE);
    const uint8_t *data = n ? psp_ptr(p, buf, n) : NULL;
    if (!fs_mkdirs(s->dir)) { LOGW(SUB_MACHINE, "savedata: can't create %s", s->dir); return 0x80110385u; }
    memset(&f, 0, sizeof f);
    if (!fs_join(path, s->dir, "PARAM.SFO") || !sfo_read(path, &f) || sfo_texts)
        sfo_from_params(s, &f);   /* the texts only: the secure file list stays */
    if (s->file[0]) {
        if ((n && !data) || !in_dir(s->dir, s->file, path) || !write_file(path, data, n, t)) {
            LOGW(SUB_MACHINE, "savedata: can't write %s/%s", s->dir, s->file);
            return 0x80110385u;
        }
        mark_secure(&f, s->file, secure);
    }
    for (int k = 0; k < 4; k++) {   /* icon0, icon1, pic1, snd0, if given */
        uint32_t fd = s->a + P_ICON0 + 16u * (uint32_t)k, ib = psp_r32(p, fd), is = psp_r32(p, fd + 8);
        const uint8_t *id = ib && is ? psp_ptr(p, ib, is) : NULL;
        if (id && fs_join(path, s->dir, SYSTEM_FILES[k + 1])) write_file(path, id, is, t);
    }
    if (fs_join(path, s->dir, "PARAM.SFO")) sfo_write(path, &f, t);
    fs_set_mtime(s->dir, t);
    LOGI(SUB_MACHINE, "savedata: saved %s%s/%s (%u bytes)", s->game, s->save, s->file, n);
    return SD_OK;
}

static uint32_t read_save(sd *s, uint32_t no_data, uint32_t no_file, bool texts)
{
    psp *p = s->p;
    char path[RW_PATH_MAX];
    uint32_t n = 0, buf = psp_r32(p, s->a + P_BUF), cap = psp_r32(p, s->a + P_BUFSIZE);
    uint8_t *data, *dst;
    sfo_save f;
    if (!fs_is_dir(s->dir)) return no_data;
    if (texts && fs_join(path, s->dir, "PARAM.SFO") && sfo_read(path, &f)) {
        uint8_t *t = psp_ptr(p, s->a + P_TITLE, 0x501);
        if (t) {
            memset(t, 0, 0x500);
            memcpy(t, f.title, strlen(f.title));
            memcpy(t + 0x80, f.savetitle, strlen(f.savetitle));
            memcpy(t + 0x100, f.detail, strlen(f.detail));
            t[0x500] = (uint8_t)f.parental;
        }
    }
    if (!s->file[0]) return SD_OK;
    if (!in_dir(s->dir, s->file, path) || !(data = read_file(path, &n))) return no_file;
    if (n > cap) {
        LOGW(SUB_MACHINE, "savedata: %s is %u bytes, the game's buffer %u", path, n, cap);
        free(data);
        return SD_LOAD_BROKEN;
    }
    if (n && (dst = psp_ptr(p, buf, n)) != NULL) memcpy(dst, data, n);
    psp_w32(p, s->a + P_DATASIZE, n);
    free(data);
    LOGI(SUB_MACHINE, "savedata: loaded %s%s/%s (%u bytes)", s->game, s->save, s->file, n);
    return SD_OK;
}

static bool remove_folder(const char *dir)
{
    listing *l = malloc(sizeof *l);
    if (!l) return false;
    list(dir, false, l);
    for (int k = 0; k < l->n; k++) {
        char path[RW_PATH_MAX];
        if (fs_join(path, dir, l->names[k])) fs_remove(path);
    }
    free(l);
    return fs_rmdir(dir);
}

/* The list modes: the slot the focus points at, among saveNameList (20-byte names, "" ends). */
static bool pick_slot(sd *s, bool want_data)
{
    psp *p = s->p;
    uint32_t lst = psp_r32(p, s->a + P_LIST), focus = psp_r32(p, s->a + P_FOCUS);
    int best = -1, first_data = -1, last_data = -1, first_empty = -1, last_empty = -1, count = 0;
    int64_t best_t = 0, worst_t = 0;
    int newest = -1, oldest = -1;
    char names[64][24];
    if (!lst) return s->save[0] != 0;
    for (int k = 0; k < 64; k++) {
        char dir[RW_PATH_MAX];
        int64_t t;
        psp_str(p, lst + 20u * (uint32_t)k, names[k], 21);
        if (!names[k][0]) break;
        count++;
        if (save_dir(p, s->game, names[k], dir) && fs_is_dir(dir)) {
            t = fs_mtime(dir);
            if (first_data < 0) first_data = k;
            last_data = k;
            if (newest < 0 || t > best_t) { newest = k; best_t = t; }
            if (oldest < 0 || t < worst_t) { oldest = k; worst_t = t; }
        } else {
            if (first_empty < 0) first_empty = k;
            last_empty = k;
        }
    }
    if (!count) return false;
    switch (focus) {
    case FOCUS_LASTLIST: best = count - 1; break;
    case FOCUS_LATEST: best = newest; break;
    case FOCUS_OLDEST: best = oldest; break;
    case FOCUS_FIRSTDATA: best = first_data; break;
    case FOCUS_LASTDATA: best = last_data; break;
    case FOCUS_FIRSTEMPTY: best = first_empty; break;
    case FOCUS_LASTEMPTY: best = last_empty; break;
    default: best = 0; break;
    }
    if (want_data && (best < 0 || !(save_dir(p, s->game, names[best], s->dir) && fs_is_dir(s->dir))))
        best = newest;   /* a load or delete takes a slot with data */
    if (best < 0) best = want_data ? -1 : first_empty >= 0 ? first_empty : 0;
    if (best < 0) return false;
    snprintf(s->save, sizeof s->save, "%s", names[best]);
    for (uint32_t i = 0; i < 20; i++) psp_w8(p, s->a + P_SAVE + i, i < strlen(s->save) ? (uint8_t)s->save[i] : 0);
    return true;
}

static uint32_t op_sizes(sd *s)
{
    psp *p = s->p;
    uint32_t ms = field(s, P_MSFREE), md = field(s, P_MSDATA), ud = field(s, P_UTILDATA), result = SD_OK;
    if (ms) {
        psp_w32(p, ms, CLUSTER);
        psp_w32(p, ms + 4, FREE_CLUSTERS);
        psp_w32(p, ms + 8, FREE_CLUSTERS * (CLUSTER / 1024));
        kb_string(p, ms + 12, FREE_CLUSTERS * (CLUSTER / 1024));
    }
    if (md) {
        char game[16], save[24], dir[RW_PATH_MAX];
        uint32_t clusters;
        uint64_t bytes;
        psp_str(p, md, game, 14);
        psp_str(p, md + 16, save, 21);
        if (save_dir(p, game, save, dir) && fs_is_dir(dir)) {
            bytes = folder_bytes(dir, &clusters);
            psp_w32(p, md + 36, clusters);
            psp_w32(p, md + 40, clusters * (CLUSTER / 1024));
            kb_string(p, md + 44, clusters * (CLUSTER / 1024));
            psp_w32(p, md + 52, (uint32_t)((bytes + 32767) / 32768) * 32);
            kb_string(p, md + 56, (uint32_t)((bytes + 32767) / 32768) * 32);
        } else {
            result = SD_SIZES_NO_DATA;
        }
    }
    if (ud) {   /* what saving these params takes: the file, the icons and PARAM.SFO */
        uint32_t clusters = 1, bytes = 0, n = psp_r32(p, s->a + P_DATASIZE);
        clusters += (n + CLUSTER - 1) / CLUSTER + 1;
        bytes += n + 0x1330;
        for (int k = 0; k < 4; k++) {
            uint32_t is = psp_r32(p, s->a + P_ICON0 + 16u * (uint32_t)k + 8);
            clusters += (is + CLUSTER - 1) / CLUSTER;
            bytes += is;
        }
        psp_w32(p, ud, clusters);
        psp_w32(p, ud + 4, clusters * (CLUSTER / 1024));
        kb_string(p, ud + 8, clusters * (CLUSTER / 1024));
        psp_w32(p, ud + 16, (bytes + 32767) / 32768 * 32);
        kb_string(p, ud + 20, (bytes + 32767) / 32768 * 32);
    }
    return result;
}

/* SceUtilitySavedataIdListInfo {maxCount, resultCount, entries}; an entry: st_mode, three
   ScePspDateTime, name[20] (0x48 bytes). saveName "<>" matches every save of the game. */
static uint32_t op_list(sd *s)
{
    psp *p = s->p;
    uint32_t il = field(s, P_IDLIST), max, ents, n = 0;
    char root[RW_PATH_MAX];
    size_t gl = strlen(s->game);
    bool any = strcmp(s->save, "<>") == 0 || !s->save[0];
    listing *l;
    if (!il) return SD_OK;
    max = psp_r32(p, il);
    ents = psp_r32(p, il + 8);
    if (!p->ms_root[0] || !fs_join(root, p->ms_root, "PSP/SAVEDATA") || !(l = malloc(sizeof *l))) {
        psp_w32(p, il + 4, 0);
        return SD_OK;
    }
    list(root, true, l);
    for (int k = 0; k < l->n && n < max; k++) {
        const char *name = l->names[k];
        char dir[RW_PATH_MAX];
        int64_t t;
        uint32_t e = ents + 0x48 * n;
        if (strncmp(name, s->game, gl) != 0 || (!any && strcmp(name + gl, s->save) != 0)) continue;
        if (!fs_join(dir, root, name)) continue;
        t = fs_mtime(dir);
        psp_w32(p, e, 0x11FF);   /* a folder, rwx */
        put_time(p, e + 4, t);
        put_time(p, e + 20, t);
        put_time(p, e + 36, t);
        for (uint32_t i = 0; i < 20; i++) psp_w8(p, e + 52 + i, i < strlen(name + gl) ? (uint8_t)name[gl + i] : 0);
        n++;
    }
    free(l);
    psp_w32(p, il + 4, n);
    LOGI(SUB_MACHINE, "savedata: list %s%s: %u saves", s->game, s->save, n);
    return SD_OK;
}

/* SceUtilitySavedataFileListInfo: max secure / normal / system entries, the counts found, then
   the three entry arrays; an entry: st_mode, a word, st_size (u64), three ScePspDateTime,
   name[16] (0x50 bytes). Secure files are those PARAM.SFO lists; system files are its own. */
static uint32_t op_files(sd *s)
{
    psp *p = s->p;
    uint32_t fl = field(s, P_FILELIST), cnt[3] = {0, 0, 0};
    char path[RW_PATH_MAX];
    sfo_save f;
    listing *l;
    if (!fs_is_dir(s->dir)) return SD_RW_NO_DATA;
    if (!fl) return SD_OK;
    if (!fs_join(path, s->dir, "PARAM.SFO") || !sfo_read(path, &f)) memset(&f, 0, sizeof f);
    if (!(l = malloc(sizeof *l))) return SD_OK;
    list(s->dir, false, l);
    for (int k = 0; k < l->n; k++) {
        const char *name = l->names[k];
        int kind = 1;
        uint32_t e;
        int64_t size, t;
        for (size_t j = 0; j < sizeof SYSTEM_FILES / sizeof SYSTEM_FILES[0]; j++)
            if (!strcmp(name, SYSTEM_FILES[j])) kind = 2;
        if (kind == 1 && is_secure(&f, name)) kind = 0;
        if (cnt[kind] >= psp_r32(p, fl + 4u * (uint32_t)kind) || strlen(name) > 15 || !fs_join(path, s->dir, name)) continue;
        e = psp_r32(p, fl + 24 + 4u * (uint32_t)kind) + 0x50 * cnt[kind];
        size = fs_size(path);
        t = fs_mtime(path);
        psp_w32(p, e, 0x21FF);   /* a file, rwx */
        psp_w32(p, e + 4, 0);
        psp_w32(p, e + 8, (uint32_t)size);
        psp_w32(p, e + 12, (uint32_t)((uint64_t)size >> 32));
        put_time(p, e + 16, t);
        put_time(p, e + 32, t);
        put_time(p, e + 48, t);
        for (uint32_t i = 0; i < 16; i++) psp_w8(p, e + 64 + i, i < strlen(name) ? (uint8_t)name[i] : 0);
        cnt[kind]++;
    }
    free(l);
    for (int k = 0; k < 3; k++) psp_w32(p, fl + 12 + 4u * (uint32_t)k, cnt[k]);
    LOGI(SUB_MACHINE, "savedata: files of %s%s: %u secure, %u normal, %u system", s->game, s->save, cnt[0], cnt[1], cnt[2]);
    return SD_OK;
}

/* PspUtilitySavedataSizeInfo: secure / normal entry counts and arrays (u64 size, name[16]), then
   sectorSize, freeSectors, freeKB, freeString, neededKB, neededString, overwriteKB,
   overwriteString. neededKB is what is missing: the game reads nonzero as "not enough space"
   (US +11E780). */
static uint32_t op_getsize(sd *s)
{
    psp *p = s->p;
    uint32_t si = field(s, P_SIZEINFO), need = 0;
    if (!si) return SD_OK;
    for (int k = 0; k < 2; k++) {
        uint32_t n = psp_r32(p, si + 4u * (uint32_t)k), arr = psp_r32(p, si + 8 + 4u * (uint32_t)k);
        for (uint32_t i = 0; i < n && i < 99; i++) need += (psp_r32(p, arr + 24 * i) + 1023) / 1024;
    }
    psp_w32(p, si + 16, CLUSTER);
    psp_w32(p, si + 20, FREE_CLUSTERS);
    psp_w32(p, si + 24, FREE_CLUSTERS * (CLUSTER / 1024));
    kb_string(p, si + 28, FREE_CLUSTERS * (CLUSTER / 1024));
    psp_w32(p, si + 36, 0);
    kb_string(p, si + 40, 0);
    psp_w32(p, si + 48, need);
    kb_string(p, si + 52, need);
    return SD_OK;
}

uint32_t savedata_run(psp *p, uint32_t a)
{
    sd s;
    char path[RW_PATH_MAX];
    uint32_t r;
    memset(&s, 0, sizeof s);
    s.p = p;
    s.a = a;
    s.size = psp_r32(p, a);
    s.mode = psp_r32(p, a + P_MODE);
    psp_str(p, a + P_GAME, s.game, 14);
    psp_str(p, a + P_SAVE, s.save, 21);
    psp_str(p, a + P_FILE, s.file, 14);
    if (s.size < 0x5C8 || !p->ms_root[0]) {
        psp_stop(p, "sceUtilitySavedataInitStart: params of 0x%X bytes or no memory stick (mode %u)", s.size, s.mode);
        return SD_RW_NO_DATA;
    }
    switch (s.mode) {
    case SD_LISTLOAD: case SD_LISTSAVE: case SD_LISTDELETE:
        if (!pick_slot(&s, s.mode != SD_LISTSAVE)) return s.mode == SD_LISTSAVE ? 0x80110385u : s.mode == SD_LISTDELETE ? SD_DELETE_NO_DATA : SD_LOAD_NO_DATA;
        break;
    default: break;
    }
    if (s.mode != SD_LIST && s.mode != SD_SIZES && !save_dir(p, s.game, s.save, s.dir)) return SD_RW_NO_DATA;
    switch (s.mode) {
    case SD_AUTOLOAD: case SD_LOAD: case SD_LISTLOAD:
        r = read_save(&s, SD_LOAD_NO_DATA, SD_LOAD_NO_DATA, true);
        break;
    case SD_AUTOSAVE: case SD_SAVE: case SD_LISTSAVE:
        r = write_save(&s, has_key(&s), true);
        break;
    case SD_MAKEDATASECURE: case SD_MAKEDATA: {
        bool fresh = !fs_is_dir(s.dir);
        r = write_save(&s, s.mode == SD_MAKEDATASECURE, true);
        if (fresh && r == SD_OK) p->sd_made_vblank = p->vblanks;   /* the first save's notice (hle_misc.c) */
        break;
    }
    case SD_WRITEDATASECURE: case SD_WRITEDATA:
        r = fs_is_dir(s.dir) ? write_save(&s, s.mode == SD_WRITEDATASECURE, false) : SD_RW_NO_DATA;
        break;
    case SD_READDATASECURE: case SD_READDATA:
        r = read_save(&s, SD_RW_NO_DATA, SD_RW_FILE_NOT_FOUND, true);
        break;
    case SD_LISTDELETE: case SD_AUTODELETE: case SD_DELETE: case SD_DELETEDATA:
        r = fs_is_dir(s.dir) ? (remove_folder(s.dir) ? SD_OK : 0x80110344u) : s.mode == SD_DELETEDATA ? SD_RW_NO_DATA : SD_DELETE_NO_DATA;
        if (!r) LOGI(SUB_MACHINE, "savedata: deleted %s%s", s.game, s.save);
        break;
    case SD_ERASESECURE: case SD_ERASE:
        if (!fs_is_dir(s.dir)) r = SD_RW_NO_DATA;
        else if (!in_dir(s.dir, s.file, path) || !fs_remove(path)) r = SD_RW_FILE_NOT_FOUND;
        else r = SD_OK;
        break;
    case SD_SIZES: r = op_sizes(&s); break;
    case SD_LIST: r = op_list(&s); break;
    case SD_FILES: r = op_files(&s); break;
    case SD_GETSIZE: r = op_getsize(&s); break;
    default:
        psp_stop(p, "sceUtilitySavedataInitStart: mode %u isn't written yet (game \"%s\", save \"%s\")", s.mode, s.game, s.save);
        return SD_RW_NO_DATA;
    }
    LOGD(SUB_MACHINE, "savedata: mode %u, %s%s/%s -> 0x%08X", s.mode, s.game, s.save, s.file, r);
    return r;
}
