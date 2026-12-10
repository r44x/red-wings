#include "recomp/recomp.h"

#include "core/fs.h"
#include "core/log.h"
#include "core/paths.h"
#include "recomp/known.h"
#include "recomp/rw_rt.h"
#include "recomp/tcc_build.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#define LIB_NAME "game.dll"
#else
#include <dlfcn.h>
#define LIB_NAME "game.so"
#endif

typedef struct { uint32_t *v; size_t n, cap; } u32_list;

static void add(u32_list *l, uint32_t v)
{
    if (l->n == l->cap) {
        size_t cap = l->cap ? l->cap * 2 : 1024;
        uint32_t *p = realloc(l->v, cap * sizeof *p);
        if (!p) return;
        l->v = p;
        l->cap = cap;
    }
    l->v[l->n++] = v;
}

static int cmp_u32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}

/* ---- where ---- */

static char recomp_base[RW_PATH_MAX];

void recomp_set_base(const char *dir)
{
    snprintf(recomp_base, sizeof recomp_base, "%s", dir ? dir : "");
}

bool recomp_paths(const psp *p, char *dir, size_t dir_cap, char *build_id, size_t id_cap)
{
    uint64_t h = 0xCBF29CE484222325ull;   /* FNV-1a over the code segment as loaded */
    char name[32], base[RW_PATH_MAX];
    uint32_t text = p->mod.seg_addr[0], size = p->mod.seg_size[0];
    for (uint32_t a = text; a < text + size; a++) {
        const uint8_t *pg = p->cpu->page[(a & 0x1FFFFFFFu) >> ALG_PAGE_BITS];
        h = (h ^ (pg ? pg[a & 0xFFFFu] : 0)) * 0x100000001B3ull;
    }
    h = (h ^ text) * 0x100000001B3ull;
    snprintf(name, sizeof name, "%016llx", (unsigned long long)h);
    if (recomp_base[0]) snprintf(base, sizeof base, "%s", recomp_base);
    else if (!fs_join(base, paths_data_dir(), "recomp")) return false;
    if (dir_cap < RW_PATH_MAX || !fs_join(dir, base, name)) return false;
    return snprintf(build_id, id_cap, "cg%d-%s", RW_CODEGEN_VERSION, name) < (int)id_cap;
}

/* ---- hints: entry points that ran on the interpreter ---- */

static u32_list hints_now;
static uint8_t *hint_seen;
static uint32_t hint_text, hint_words;

static void on_interp(alg_cpu *c, uint32_t pc)
{
    uint32_t i = (pc - hint_text) >> 2;
    (void)c;
    if ((pc & 3) || i >= hint_words || hint_seen[i]) return;
    hint_seen[i] = 1;
    add(&hints_now, pc);
}

static void read_hints(const char *dir, u32_list *out)
{
    char path[RW_PATH_MAX], line[32];
    FILE *f;
    if (!fs_join(path, dir, "hints.txt") || !(f = fs_open(path, "rb"))) return;
    while (fgets(line, sizeof line, f)) {
        unsigned long v = strtoul(line, NULL, 16);
        if (v) add(out, (uint32_t)v);
    }
    fclose(f);
}

size_t recomp_hint_count(const char *dir)
{
    u32_list h = {0};
    size_t n;
    read_hints(dir, &h);
    n = h.n;
    free(h.v);
    return n;
}

int recomp_save_hints(const char *dir)
{
    u32_list all = {0};
    char path[RW_PATH_MAX], tmp[RW_PATH_MAX + 8];
    FILE *f;
    size_t before, n = 0;
    if (!hints_now.n) return 0;
    read_hints(dir, &all);
    before = all.n;
    for (size_t k = 0; k < hints_now.n; k++) add(&all, hints_now.v[k]);
    qsort(all.v, all.n, sizeof *all.v, cmp_u32);
    for (size_t k = 0; k < all.n; k++)
        if (!n || all.v[n - 1] != all.v[k]) all.v[n++] = all.v[k];
    /* written aside, then renamed: runs sharing the folder (the deep test) never read half a file */
    if (fs_mkdirs(dir) && fs_join(path, dir, "hints.txt")) {
        snprintf(tmp, sizeof tmp, "%s.%05u", path, (unsigned)(((uintptr_t)&all ^ (uintptr_t)time(NULL)) % 100000u));
        if ((f = fs_open(tmp, "wb")) != NULL) {
            for (size_t k = 0; k < n; k++) fprintf(f, "%08X\n", all.v[k]);
            if (fclose(f) != 0 || !fs_rename(tmp, path)) fs_remove(tmp);
        }
    }
    free(all.v);
    LOGI(SUB_CPU, "recompiler hints: %zu entry points ran on the interpreter (%zu in hints.txt)", hints_now.n, n);
    return (int)(n > before ? n - before : 0);
}

/* ---- building ---- */

bool recomp_built(const char *dir, const char *build_id)
{
    char path[RW_PATH_MAX], line[128];
    FILE *f;
    bool ok = false;
    if (!fs_join(path, dir, "built.ini") || !(f = fs_open(path, "rb"))) return false;
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (strncmp(line, "build_id=", 9) == 0 && strcmp(line + 9, build_id) == 0) ok = true;
    }
    fclose(f);
    return ok && fs_join(path, dir, LIB_NAME) && fs_is_file(path);
}

bool recomp_build(const psp *p, const char *dir, cg_stats *st, char *msg, size_t cap)
{
    char dir2[RW_PATH_MAX], build_id[64], src[RW_PATH_MAX], lib[RW_PATH_MAX], log[RW_PATH_MAX], stamp[RW_PATH_MAX];
    u32_list ents = {0}, hints = {0};
    cg_module cm;
    char **files = NULL;
    int nfiles = 0;
    bool ok;
    FILE *f;

    if (!recomp_paths(p, dir2, sizeof dir2, build_id, sizeof build_id)) {
        snprintf(msg, cap, "path too long");
        return false;
    }
    if (!fs_join(src, dir, "src") || !fs_join(lib, dir, LIB_NAME) || !fs_join(log, dir, "build.log") ||
        !fs_join(stamp, dir, "built.ini") || !fs_mkdirs(src)) {
        snprintf(msg, cap, "can't create %.400s", dir);
        return false;
    }
    fs_remove(stamp);
    add(&ents, p->mod.module_start);
    for (int k = 0; k < p->mod.nimports; k++) add(&ents, p->mod.imports[k].stub);
    read_hints(dir, &hints);   /* what earlier sessions ran on the interpreter */
    memset(&cm, 0, sizeof cm);
    cm.build_id = build_id;
    cm.text = p->mod.seg_addr[0];
    cm.text_size = p->mod.seg_size[0];
    /* pointers into the code anywhere in the module: function tables and vtables sit in the
       read-only data after the code (segment 0) as well as in the data segment. Words of code
       rarely look like such pointers (a j to the game's code is 0x0A2xxxxx), and each candidate
       must decode as a function. */
    cm.data = p->mod.seg_addr[0];
    cm.data_size = p->mod.end - p->mod.seg_addr[0];
    cm.entries = ents.v;
    cm.nentries = ents.n;
    cm.hints = hints.v;
    cm.nhints = hints.n;
    ok = cg_generate(p->cpu, &cm, src, &files, &nfiles, st, msg, cap);
    free(ents.v);
    free(hints.v);
    if (!ok) return false;
    LOGI(SUB_CPU, "recompiler: %d functions (%llu through pointers), %llu instructions (%.1f%% as C), %llu entry points, %d files",
         st->functions, (unsigned long long)st->pointer_entries, (unsigned long long)st->instructions,
         st->instructions ? 100.0 * (double)st->native / (double)st->instructions : 0.0,
         (unsigned long long)st->entries, st->files);
    ok = tcc_build_module((const char *const *)files, nfiles, lib, src, log, msg, cap);
    for (int k = 0; k < nfiles; k++) free(files[k]);
    free(files);
    if (!ok) return false;
    if (!(f = fs_open(stamp, "wb"))) {
        snprintf(msg, cap, "can't write %.400s", stamp);
        return false;
    }
    fprintf(f, "build_id=%s\nfunctions=%d\ninstructions=%llu\nnative=%llu\nhints=%zu\n", build_id, st->functions,
            (unsigned long long)st->instructions, (unsigned long long)st->native, recomp_hint_count(dir));
    return fclose(f) == 0;
}

/* ---- loading ---- */

/* the interpreter's own C library, so native and interpreted maths agree */
static double rt_nearbyint(double x) { return nearbyint(x); }
static double rt_trunc(double x) { return trunc(x); }
static double rt_ceil(double x) { return ceil(x); }
static double rt_floor(double x) { return floor(x); }
static float rt_sqrtf(float x) { return sqrtf(x); }
static int rt_known(alg_cpu *c, int id, uint32_t param) { return known_run(c, id, param) ? 1 : 0; }

static const rw_rt *rt_api(void)
{
    static rw_rt rt;
    rt.abi = RW_MODULE_ABI;
    rt.step = alg_step;
    rt.vfpu = alg_vfpu;
    rt.vfpu_move = alg_vfpu_move;
    rt.f_nearbyint = rt_nearbyint;
    rt.f_trunc = rt_trunc;
    rt.f_ceil = rt_ceil;
    rt.f_floor = rt_floor;
    rt.f_sqrtf = rt_sqrtf;
    rt.known = rt_known;
    return &rt;
}

bool recomp_load_file(alg_cpu **cp, const char *lib, const char *build_id, uint32_t text, uint32_t size,
                      char *msg, size_t cap)
{
    rw_module_fn get = NULL;
    const rw_module *m;
    alg_native_fn *table;
    alg_cpu *c;
    uint32_t used = 0;
    if (!fs_is_file(lib)) {
        snprintf(msg, cap, "%.400s is missing", lib);
        return false;
    }
#ifdef _WIN32
    {
        wchar_t wpath[RW_PATH_MAX];
        HMODULE h;
        if (!MultiByteToWideChar(CP_UTF8, 0, lib, -1, wpath, RW_PATH_MAX)) { snprintf(msg, cap, "bad path"); return false; }
        if (!(h = LoadLibraryW(wpath))) {
            snprintf(msg, cap, "can't load %.400s (error %lu)", lib, (unsigned long)GetLastError());
            return false;
        }
        get = (rw_module_fn)(void (*)(void))GetProcAddress(h, "rw_module_main");
    }
#else
    {
        void *h = dlopen(lib, RTLD_NOW | RTLD_LOCAL);
        if (!h) {
            snprintf(msg, cap, "can't load %.400s: %s", lib, dlerror());
            return false;
        }
        *(void **)&get = dlsym(h, "rw_module_main");
    }
#endif
    if (!get || !(m = get(rt_api()))) {
        snprintf(msg, cap, "%.400s isn't a module for this version of Red-Wings", lib);
        return false;
    }
    if (m->abi != RW_MODULE_ABI || (build_id && strcmp(m->build_id, build_id) != 0)) {
        snprintf(msg, cap, "%.400s was built for other code (ABI %u, build %s)", lib, (unsigned)m->abi, m->build_id);
        return false;
    }
    if (!m->cpu || (m->cpu != *cp && m->cpu->native)) {
        snprintf(msg, cap, "%.400s is in use by another machine", lib);
        return false;
    }
    table = calloc(size / 4 + 1, sizeof *table);
    if (!table) { snprintf(msg, cap, "out of memory"); return false; }
    for (uint32_t k = 0; k < m->count; k++) {
        uint32_t pc = m->entries[k].pc;
        if (pc - text < size && !(pc & 3)) { table[(pc - text) >> 2] = m->entries[k].fn; used++; }
    }
    recomp_unload(*cp);
    if (m->cpu != *cp) {
        *m->cpu = **cp;
        *cp = m->cpu;
    }
    c = *cp;
    c->native = table;
    c->native_base = text;
    c->native_count = size / 4;
    c->native_depth = 0;
    LOGI(SUB_CPU, "recompiled code loaded: %u entry points over 0x%08X-0x%08X", used, text, text + size);
    return true;
}

void recomp_unload(alg_cpu *c)
{
    free(c->native);
    c->native = NULL;
    c->native_count = 0;
    c->on_interp = NULL;
}

bool recomp_load(psp *p, const char *dir, char *msg, size_t cap)
{
    char d[RW_PATH_MAX], build_id[64], lib[RW_PATH_MAX];
    uint32_t text = p->mod.seg_addr[0], size = p->mod.seg_size[0];
    if (!recomp_paths(p, d, sizeof d, build_id, sizeof build_id) || !fs_join(lib, dir, LIB_NAME)) {
        snprintf(msg, cap, "path too long");
        return false;
    }
    if (!recomp_built(dir, build_id)) {
        snprintf(msg, cap, "not recompiled yet (rw --cli recompile)");
        return false;
    }
    if (!recomp_load_file(&p->cpu, lib, build_id, text, size, msg, cap)) return false;
    free(hint_seen);
    hints_now.n = 0;
    hint_seen = calloc(size / 4 + 1, 1);
    hint_text = text;
    hint_words = hint_seen ? size / 4 : 0;
    p->cpu->on_interp = on_interp;
    return true;
}
