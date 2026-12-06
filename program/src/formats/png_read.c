#include "formats/png_read.h"

#include "formats/inflate.h"

#include <stdlib.h>
#include <string.h>

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

static int paeth(int a, int b, int c)
{
    int p = a + b - c, pa = abs(p - a), pb = abs(p - b), pc = abs(p - c);
    return pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
}

uint8_t *png_read_rgba(const uint8_t *data, size_t n, int *w, int *h)
{
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    static const int channels[7] = {1, 0, 3, 1, 2, 0, 4};
    uint8_t pal[256 * 4], *z = NULL, *raw = NULL, *out = NULL;
    size_t zn = 0, pos = 8;
    uint32_t width = 0, height = 0;
    int type = -1, ch = 0;
    long got;
    memset(pal, 255, sizeof pal);
    if (n < 8 || memcmp(data, sig, 8) != 0) return NULL;
    while (pos + 12 <= n) {
        uint32_t len = be32(data + pos);
        const uint8_t *tag = data + pos + 4, *body = data + pos + 8;
        if (len > n - pos - 12) break;
        if (memcmp(tag, "IHDR", 4) == 0 && len >= 13) {
            width = be32(body);
            height = be32(body + 4);
            type = body[9];
            /* 8 bits per sample, deflate, adaptive filters, no interlacing */
            if (body[8] != 8 || body[10] || body[11] || body[12] || type > 6 || !channels[type]) goto fail;
            ch = channels[type];
        } else if (memcmp(tag, "PLTE", 4) == 0) {
            for (uint32_t i = 0; i < len / 3 && i < 256; i++) memcpy(pal + i * 4, body + i * 3, 3);
        } else if (memcmp(tag, "tRNS", 4) == 0 && type == 3) {
            for (uint32_t i = 0; i < len && i < 256; i++) pal[i * 4 + 3] = body[i];
        } else if (memcmp(tag, "IDAT", 4) == 0) {
            uint8_t *nz = realloc(z, zn + len);
            if (!nz) goto fail;
            z = nz;
            memcpy(z + zn, body, len);
            zn += len;
        } else if (memcmp(tag, "IEND", 4) == 0) {
            break;
        }
        pos += 12 + (size_t)len;
    }
    if (!ch || !z || width == 0 || height == 0 || width > 4096 || height > 4096) goto fail;
    {
        size_t stride = (size_t)width * (size_t)ch, need = (stride + 1) * height;
        raw = malloc(need);
        out = malloc((size_t)width * height * 4);
        if (!raw || !out) goto fail;
        got = zlib_decompress(z, zn, raw, need);
        if (got != (long)need) goto fail;
        /* undo the filters, row by row, in place */
        for (uint32_t y = 0; y < height; y++) {
            uint8_t *row = raw + y * (stride + 1) + 1, *up = y ? row - stride - 1 : NULL;
            int f = row[-1];
            for (size_t x = 0; x < stride; x++) {
                int a = x >= (size_t)ch ? row[x - ch] : 0, b = up ? up[x] : 0, c = up && x >= (size_t)ch ? up[x - ch] : 0;
                switch (f) {
                case 0: break;
                case 1: row[x] = (uint8_t)(row[x] + a); break;
                case 2: row[x] = (uint8_t)(row[x] + b); break;
                case 3: row[x] = (uint8_t)(row[x] + (a + b) / 2); break;
                case 4: row[x] = (uint8_t)(row[x] + paeth(a, b, c)); break;
                default: goto fail;
                }
            }
            for (uint32_t x = 0; x < width; x++) {
                const uint8_t *s = row + (size_t)x * ch;
                uint8_t *d = out + ((size_t)y * width + x) * 4;
                switch (type) {
                case 0: d[0] = d[1] = d[2] = s[0]; d[3] = 255; break;
                case 2: d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = 255; break;
                case 3: memcpy(d, pal + s[0] * 4, 4); break;
                case 4: d[0] = d[1] = d[2] = s[0]; d[3] = s[1]; break;
                default: memcpy(d, s, 4); break;
                }
            }
        }
    }
    free(z);
    free(raw);
    *w = (int)width;
    *h = (int)height;
    return out;
fail:
    free(z);
    free(raw);
    free(out);
    return NULL;
}
