/* rw-ovtool: the build's helper for program/overlay.json (no SDL).
     ovtool check <overlay.json>                      reads it; errors as "file: line N: what"
     ovtool embed <overlay.json> <out.c> <symbol>     the same, then writes it as a C array
     ovtool manifest <overlay.json> <recomplauncher.json> [--check]
                                                      rewrites the manifest's "settings" from it
                                                      (--check: only says whether it is current)
     ovtool icon <overlay.json> <out.png> [size]      the program's icon: the header's tile with the
                                                      initials (256 pixels by default), for packages
   The build embeds the definition (a JSON error fails the build) and keeps the manifest's settings
   in step with the overlay, so RecompLauncher offers the same options as F1. */
#include "core/json.h"
#include "ui/overlay_def.h"
#include "ui/ui_canvas.h"
#include "ui/ui_text.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char *read_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    char *buf;
    long n;
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0 || (n = ftell(f)) < 0 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return NULL; }
    buf = malloc((size_t)n + 1);
    if (buf && fread(buf, 1, (size_t)n, f) != (size_t)n) { free(buf); buf = NULL; }
    fclose(f);
    if (buf) { buf[n] = 0; *len = (size_t)n; }
    return buf;
}

static bool load(const char *path, ov_def *d, char **text, size_t *len)
{
    char err[256];
    *text = read_file(path, len);
    if (!*text) { fprintf(stderr, "%s: cannot read\n", path); return false; }
    if (!ov_def_load(d, *text, *len, err, sizeof err)) {
        fprintf(stderr, "%s: %s\n", path, err);
        return false;
    }
    return true;
}

static int embed(const char *json, const char *out, const char *sym)
{
    ov_def d;
    char *text;
    size_t len;
    FILE *f;
    if (!load(json, &d, &text, &len)) return 1;
    ov_def_free(&d);
    f = fopen(out, "wb");
    if (!f) { fprintf(stderr, "%s: cannot write\n", out); free(text); return 1; }
    fprintf(f, "/* Generated from overlay.json by rw-ovtool: do not edit. */\n#include <stddef.h>\n\n");
    fprintf(f, "const char %s[] = {", sym);
    /* bytes past 127 (UTF-8) as '\xNN', which fits a char whether it is signed or not */
    for (size_t i = 0; i < len; i++) {
        unsigned char b = (unsigned char)text[i];
        fprintf(f, b < 128 ? "%s%d," : "%s'\\x%02X',", i % 24 ? "" : "\n    ", b);
    }
    fprintf(f, "\n    0};\nconst size_t %s_len = %zu;\n", sym, len);
    free(text);
    return fclose(f) == 0 ? 0 : 1;
}

static int manifest(const char *json, const char *path, bool check)
{
    ov_def d;
    char *text, *man, *settings, *result, err[256];
    size_t len, mlen, cap = 1 << 20, indent = 0, ls;
    json_value *root;
    const json_value *v;
    int rc = 1;
    if (!load(json, &d, &text, &len)) return 1;
    free(text);
    man = read_file(path, &mlen);
    if (!man) { fprintf(stderr, "%s: cannot read\n", path); ov_def_free(&d); return 1; }
    root = json_parse(man, mlen, err, sizeof err);
    if (!root) { fprintf(stderr, "%s: %s\n", path, err); free(man); ov_def_free(&d); return 1; }
    v = json_get(root, "settings");
    if (!v || v->type != JSON_ARRAY) {
        fprintf(stderr, "%s: needs a top-level \"settings\": [] for the overlay's settings\n", path);
        goto done;
    }
    /* indent the array like the line that holds "settings" */
    for (ls = v->start; ls > 0 && man[ls - 1] != '\n'; ls--) {}
    while (man[ls + indent] == ' ') indent++;
    settings = malloc(cap);
    result = malloc(mlen + cap);
    if (!settings || !result || !ov_def_manifest_settings(&d, settings, cap, (int)indent)) {
        fprintf(stderr, "%s: out of memory\n", path);
        free(settings);
        free(result);
        goto done;
    }
    memcpy(result, man, v->start);
    strcpy(result + v->start, settings);
    strcat(result + v->start, man + v->end);
    if (strcmp(result, man) == 0) {
        rc = 0;
    } else if (check) {
        fprintf(stderr, "%s: its settings differ from overlay.json: build the project to update it\n", path);
    } else {
        FILE *f = fopen(path, "wb");
        if (f && fwrite(result, 1, strlen(result), f) == strlen(result) && fclose(f) == 0) {
            printf("%s: settings updated from overlay.json\n", path);
            rc = 0;
        } else {
            fprintf(stderr, "%s: cannot write\n", path);
        }
    }
    free(settings);
    free(result);
done:
    json_free(root);
    free(root);
    free(man);
    ov_def_free(&d);
    return rc;
}

/* ---- icon: the program's icon, the launcher's header tile (the initials on the accent gradient) ---- */

static uint32_t crc_table[256];

static uint32_t crc32_update(uint32_t c, const uint8_t *p, size_t n)
{
    if (!crc_table[1])
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t v = i;
            for (int k = 0; k < 8; k++) v = v & 1 ? 0xEDB88320u ^ (v >> 1) : v >> 1;
            crc_table[i] = v;
        }
    c ^= 0xFFFFFFFFu;
    while (n--) c = crc_table[(c ^ *p++) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

static void be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

static bool png_chunk(FILE *f, const char *type, const uint8_t *data, size_t n)
{
    uint8_t head[8], tail[4];
    uint32_t c = crc32_update(0, (const uint8_t *)type, 4);
    be32(head, (uint32_t)n);
    memcpy(head + 4, type, 4);
    if (n) c = crc32_update(c, data, n);
    be32(tail, c);
    return fwrite(head, 1, 8, f) == 8 && (n == 0 || fwrite(data, 1, n, f) == n) && fwrite(tail, 1, 4, f) == 4;
}

/* An RGBA PNG, its zlib stream in stored (uncompressed) blocks: small icons need nothing better, and the
   build tool stays free of a compressor. */
static bool write_png(const char *path, const uint8_t *rgba, int w, int h)
{
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    size_t row = (size_t)w * 4 + 1, raw_n = row * (size_t)h, blocks = raw_n / 65535 + 1;
    size_t z_n = 2 + raw_n + blocks * 5 + 4, pos = 0, done = 0;
    uint8_t *raw = malloc(raw_n), *z = malloc(z_n), ihdr[13];
    uint32_t a = 1, b = 0;
    FILE *f;
    bool ok;
    if (!raw || !z) { free(raw); free(z); return false; }
    for (int y = 0; y < h; y++) {
        raw[row * (size_t)y] = 0;   /* filter: none */
        memcpy(raw + row * (size_t)y + 1, rgba + (size_t)y * (size_t)w * 4, (size_t)w * 4);
    }
    z[pos++] = 0x78;
    z[pos++] = 0x01;
    while (done < raw_n || done == 0) {
        size_t n = raw_n - done > 65535 ? 65535 : raw_n - done;
        z[pos++] = done + n == raw_n ? 1 : 0;
        z[pos++] = (uint8_t)n; z[pos++] = (uint8_t)(n >> 8);
        z[pos++] = (uint8_t)~n; z[pos++] = (uint8_t)(~n >> 8);
        memcpy(z + pos, raw + done, n);
        pos += n;
        done += n;
        if (n == 0) break;
    }
    for (size_t i = 0; i < raw_n; i++) {   /* Adler-32 */
        a = (a + raw[i]) % 65521;
        b = (b + a) % 65521;
    }
    be32(z + pos, (b << 16) | a);
    pos += 4;
    be32(ihdr, (uint32_t)w);
    be32(ihdr + 4, (uint32_t)h);
    ihdr[8] = 8; ihdr[9] = 6; ihdr[10] = 0; ihdr[11] = 0; ihdr[12] = 0;   /* 8-bit RGBA */
    f = fopen(path, "wb");
    ok = f && fwrite(sig, 1, 8, f) == 8 && png_chunk(f, "IHDR", ihdr, 13) && png_chunk(f, "IDAT", z, pos) &&
         png_chunk(f, "IEND", NULL, 0);
    if (f && fclose(f) != 0) ok = false;
    free(raw);
    free(z);
    return ok;
}

/* The same tile as the launcher's and the overlay's header (64 units, corner 16, the initials at 22 in
   Space Grotesk Bold), at size x size pixels on a transparent background. */
static int icon(const char *json, const char *out, int size)
{
    ov_def d;
    char *text;
    size_t len;
    canvas c;
    ui_type t;
    float s = (float)size, iw;
    bool ok;
    if (size < 16 || size > 1024) { fprintf(stderr, "icon: size 16 to 1024\n"); return 2; }
    if (!load(json, &d, &text, &len)) return 1;
    if (!canvas_init(&c, size, size)) { ov_def_free(&d); free(text); return 1; }
    canvas_clear(&c, ui_rgba(0, 0, 0, 0));
    canvas_round_rect_gradient(&c, 0, 0, s, s, s * 16 / 64, ui_hex(0x7B63F0, 1), ui_hex(0x3F25C4, 1), 0, 0, 1, 1);
    t = ui_type_of(UI_TITLE_700, s * 22 / 64, 1.2f);
    iw = ui_text_width(&t, d.initials);
    ui_text(&c, &t, (s - iw) / 2, (s - s * 22 / 64 * 1.2f) / 2, d.initials, ui_hex(0xFFFFFF, 1));
    ok = write_png(out, c.px, size, size);
    if (ok) printf("%s (%dx%d, \"%s\")\n", out, size, size, d.initials);
    else fprintf(stderr, "%s: cannot write\n", out);
    canvas_free(&c);
    ui_text_flush();
    ov_def_free(&d);
    free(text);
    return ok ? 0 : 1;
}

int main(int argc, char **argv)
{
    if (argc == 3 && strcmp(argv[1], "check") == 0) {
        ov_def d;
        char *text;
        size_t len;
        if (!load(argv[2], &d, &text, &len)) return 1;
        printf("%s: %d rows, up to %d players\n", argv[2], d.nrows, d.max_players);
        ov_def_free(&d);
        free(text);
        return 0;
    }
    if (argc == 5 && strcmp(argv[1], "embed") == 0) return embed(argv[2], argv[3], argv[4]);
    if ((argc == 4 || argc == 5) && strcmp(argv[1], "manifest") == 0)
        return manifest(argv[2], argv[3], argc == 5 && strcmp(argv[4], "--check") == 0);
    if ((argc == 4 || argc == 5) && strcmp(argv[1], "icon") == 0)
        return icon(argv[2], argv[3], argc == 5 ? atoi(argv[4]) : 256);
    fprintf(stderr, "usage: rw-ovtool check <overlay.json>\n"
                    "       rw-ovtool embed <overlay.json> <out.c> <symbol>\n"
                    "       rw-ovtool manifest <overlay.json> <recomplauncher.json> [--check]\n"
                    "       rw-ovtool icon <overlay.json> <out.png> [size]\n");
    return 2;
}
