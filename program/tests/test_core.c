/* core/: config round trip, path helpers, file sizes, JSON, zip archives. No game data. */
#include "test.h"

#include "core/config.h"
#include "core/fs.h"
#include "core/json.h"
#include "core/zip.h"

static void test_json(void)
{
    char err[128];
    const char *text = "\xEF\xBB\xBF{\"a\": [1, -2.5e1, true, null], \"s\": \"x\\u00e9\\n\\\"q\\\"\", \"o\": {}}";
    json_value *v = json_parse(text, strlen(text), err, sizeof err), *bad;
    char out[64] = "";
    CHECK(v != NULL);
    if (v) {
        const json_value *a = json_get(v, "a");
        CHECK(a && a->type == JSON_ARRAY && a->count == 4);
        CHECK(a && a->items[1].number == -25.0);
        CHECK(a && a->items[2].type == JSON_TRUE && a->items[3].type == JSON_NULL);
        CHECK_STR(json_string(v, "s", "?"), "x\xC3\xA9\n\"q\"");
        CHECK(json_get(v, "o") && json_get(v, "o")->type == JSON_OBJECT);
        CHECK(json_number(v, "missing", 7) == 7);
        json_free(v);
        free(v);
    }
    /* errors say where */
    bad = json_parse("{\n\"a\": 1,\n\"a\": 2}", 17, err, sizeof err);
    CHECK(bad == NULL);
    CHECK_STR(err, "line 3: the same key twice in an object");
    bad = json_parse("[1,\n2,]", 7, err, sizeof err);
    CHECK(bad == NULL && strncmp(err, "line 2:", 7) == 0);
    bad = json_parse("{} x", 4, err, sizeof err);
    CHECK(bad == NULL);
    json_quote(out, sizeof out, "a\"b\\c\n");
    CHECK_STR(out, "\"a\\\"b\\\\c\\n\"");
}

static void test_zip(void)
{
    char err[256], a[RW_PATH_MAX], b[RW_PATH_MAX], sub[RW_PATH_MAX], f[RW_PATH_MAX];
    unsigned char big[70000];
    FILE *in;
    for (size_t i = 0; i < sizeof big; i++) big[i] = (unsigned char)(i * 7);
    CHECK(zip_crc32(0, "123456789", 9) == 0xCBF43926u);   /* the published check value */
    snprintf(a, sizeof a, "test_zip_in");
    snprintf(b, sizeof b, "test_zip_out");
    fs_join(sub, a, "slot");
    CHECK(fs_mkdirs(sub));
    fs_join(f, a, "settings.sav");
    CHECK(write_file(f, "hello", 5));
    fs_join(f, sub, "big.sav");
    CHECK(write_file(f, big, sizeof big));
    CHECK(zip_write_dir("test_zip.zip", a, err, sizeof err));
    CHECK(zip_extract("test_zip.zip", b, err, sizeof err));
    fs_join(f, b, "settings.sav");
    CHECK(fs_size(f) == 5);
    fs_remove(f);
    fs_join(sub, b, "slot");
    fs_join(f, sub, "big.sav");
    CHECK(fs_size(f) == (int64_t)sizeof big);
    in = fopen(f, "rb");
    if (in) {
        static unsigned char back[70000];
        CHECK(fread(back, 1, sizeof back, in) == sizeof back && memcmp(back, big, sizeof big) == 0);
        fclose(in);
    }
    fs_remove(f);
    fs_rmdir(sub);
    fs_rmdir(b);
    /* a damaged archive is refused */
    CHECK(write_file("test_zip_bad.zip", "PK\x03\x04 not really", 16));
    CHECK(!zip_extract("test_zip_bad.zip", b, err, sizeof err));
    fs_remove("test_zip_bad.zip");
    fs_remove("test_zip.zip");
    fs_join(f, a, "settings.sav");
    fs_remove(f);
    fs_join(sub, a, "slot");
    fs_join(f, sub, "big.sav");
    fs_remove(f);
    fs_rmdir(sub);
    fs_rmdir(a);
    fs_rmdir(b);
}

int main(void)
{
    config c, d;
    char p[RW_PATH_MAX];

    config_init(&c);
    CHECK(config_set(&c, "video_vsync", "1"));
    CHECK(config_set(&c, "games_dir", "C:/games"));
    CHECK(config_set(&c, "video_vsync", "0"));   /* replaces */
    CHECK(config_set(&c, "p1_key_a", ""));        /* an unbound key is kept as empty */
    CHECK(config_save(&c, "test_core.ini"));
    config_init(&d);
    CHECK(config_load(&d, "test_core.ini"));
    CHECK_STR(config_get(&d, "video_vsync", "?"), "0");
    CHECK_STR(config_get(&d, "games_dir", "?"), "C:/games");
    CHECK_STR(config_get(&d, "p1_key_a", "?"), "");
    CHECK_STR(config_get(&d, "missing", "fallback"), "fallback");
    config_unset(&d, "games_dir");
    CHECK_STR(config_get(&d, "games_dir", "gone"), "gone");
    /* many entries (every player's bindings) */
    for (int i = 0; i < 500; i++) {
        char k[32];
        snprintf(k, sizeof k, "p%d_key_x%d", i % 16, i);
        CHECK(config_set(&d, k, "Space"));
    }
    CHECK(d.count == 502);
    config_free(&c);
    config_free(&d);
    CHECK(fs_size("test_core.ini") > 0);
    CHECK(fs_remove("test_core.ini"));
    CHECK(fs_size("test_core.ini") == -1);

    CHECK(fs_join(p, "a", "b.cue"));
    CHECK_STR(fs_basename(p), "b.cue");
    CHECK(fs_has_ext(p, ".CUE"));
    CHECK(!fs_has_ext(p, ".iso"));

    test_json();
    test_zip();
    TEST_DONE();
}
