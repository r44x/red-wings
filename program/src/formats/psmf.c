/* PSMF demuxer (see psmf.h). The program stream layout is ISO/IEC 13818-1: pack headers (0xBA),
 * PES packets with a 16-bit length, the end code 0xB9. */
#include "formats/psmf.h"

#include <stdlib.h>
#include <string.h>

static uint32_t be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static int append(uint8_t **buf, size_t *len, size_t *cap, const uint8_t *p, size_t n)
{
    if (*len + n > *cap) {
        size_t c = *cap ? *cap * 2 : 1 << 20;
        while (c < *len + n) c *= 2;
        uint8_t *b = realloc(*buf, c);
        if (!b) return -1;
        *buf = b;
        *cap = c;
    }
    memcpy(*buf + *len, p, n);
    *len += n;
    return 0;
}

static int push(psmf_video *v, size_t *cap, const uint8_t *p, size_t n) { return append(&v->es, &v->es_len, cap, p, n); }
static int push_audio(psmf_video *v, size_t *cap, const uint8_t *p, size_t n) { return append(&v->audio, &v->audio_len, cap, p, n); }

int psmf_demux(const uint8_t *f, size_t n, psmf_video *v)
{
    memset(v, 0, sizeof *v);
    v->first_pts = -1;
    if (n < 16 || memcmp(f, "PSMF", 4) != 0) return -1;
    size_t i = be32(f + 8), cap = 0, acap = 0;
    while (i + 4 <= n) {
        if (f[i] != 0 || f[i + 1] != 0 || f[i + 2] != 1) { i++; continue; }
        int id = f[i + 3];
        if (id == 0xB9) break;
        if (id == 0xBA) {   /* MPEG-2 pack header: 14 bytes plus stuffing */
            if (i + 14 > n) break;
            i += 14 + (f[i + 13] & 7);
            continue;
        }
        if (i + 6 > n) break;
        size_t len = (size_t)f[i + 4] << 8 | f[i + 5], body = i + 6;
        if (body + len > n) len = n - body;
        if (id == 0xE0 && len >= 3) {
            size_t hl = f[body + 2];
            if ((f[body + 1] & 0x80) && hl >= 5 && v->first_pts < 0) {
                const uint8_t *t = f + body + 3;
                v->first_pts = (int64_t)((t[0] >> 1) & 7) << 30 | (int64_t)t[1] << 22 |
                               (int64_t)(t[2] >> 1) << 15 | (int64_t)t[3] << 7 | (t[4] >> 1);
            }
            if (3 + hl < len && push(v, &cap, f + body + 3 + hl, len - 3 - hl)) goto fail;
        } else if (id == 0xBD) {
            size_t at = len >= 3 ? 3 + (size_t)f[body + 2] + 4 : len;   /* past the PES header and the prefix */
            v->audio_packets++;
            if (at < len && f[body + at - 4] == 0 && push_audio(v, &acap, f + body + at, len - at)) goto fail;
        }
        i = body + len;
    }
    /* access units: each starts at an access unit delimiter (NAL type 9) */
    size_t aucap = 64;
    v->au = malloc(aucap * sizeof *v->au);
    if (!v->au) goto fail;
    for (size_t k = 0; k + 3 < v->es_len; k++) {
        if (v->es[k] || v->es[k + 1] || v->es[k + 2] != 1 || (v->es[k + 3] & 31) != 9) continue;
        if ((size_t)v->n_au + 2 > aucap) {
            size_t *b = realloc(v->au, aucap * 2 * sizeof *v->au);
            if (!b) goto fail;
            v->au = b;
            aucap *= 2;
        }
        v->au[v->n_au++] = k > 0 && v->es[k - 1] == 0 ? k - 1 : k;   /* with a 4-byte start code's zero */
    }
    if (v->n_au == 0) v->au[v->n_au++] = 0;   /* no delimiters: one unit */
    v->au[v->n_au] = v->es_len;
    return 0;
fail:
    psmf_free(v);
    return -1;
}

void psmf_free(psmf_video *v)
{
    free(v->es);
    free(v->au);
    free(v->audio);
    memset(v, 0, sizeof *v);
}
