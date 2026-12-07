/* ATRAC3plus decoder (see atrac3plus.h). ATRAC3plus has no public specification: the frame
 * structure below and the tables in atrac3plus_tab.inc follow FFmpeg's ATRAC3+ decoder
 * (libavcodec/atrac3plus*.c, (c) 2010-2013 Maxim Poliakovski, LGPL 2.1+), read as a reference
 * (CLEAN_ROOM.md); the code is written here.
 *
 * A frame: a 0 bit, then channel units (2-bit type: 0 mono, 1 stereo, 3 end). A unit codes up to
 * 32 quantisation units over the 16 PQF subbands of 128 MDCT lines each:
 *   word lengths, scale factors, code table choices, Huffman-coded spectrum, power compensation
 *   (noise fill) levels, [stereo: subband swap and negate flags], window shapes, gain control,
 *   tones (sine waves added in the time domain), global noise.
 * Reconstruction per channel and subband: inverse quantisation and noise fill, a 256-point IMDCT
 * windowed with a sine or a steep window, gain compensation and overlap-add, tones, and the
 * 16-band inverse PQF (a 384-tap prototype) to 2048 output samples. */
#include "formats/atrac3plus.h"

#include <math.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "formats/atrac3plus_tab.inc"

#define SUBBANDS 16
#define SB_LINES 128
#define POWER_OFF 15
#define PI 3.14159265358979323846

/* ---- bits, MSB first; reads past the end give zeros ---- */

typedef struct {
    const uint8_t *b;
    size_t len, pos;   /* bytes, bits */
} bits;

static uint32_t peek(const bits *g, int n)
{
    size_t byte = g->pos >> 3;
    uint32_t v = 0;
    for (int k = 0; k < 4; k++) v = v << 8 | (byte + (size_t)k < g->len ? g->b[byte + (size_t)k] : 0u);
    v <<= g->pos & 7;
    return v >> (32 - n);
}

static int get(bits *g, int n)
{
    if (n <= 0) return 0;
    uint32_t v = peek(g, n);
    g->pos += (size_t)n;
    return (int)v;
}

static int left(const bits *g) { return g->pos >= g->len * 8 ? 0 : (int)(g->len * 8 - g->pos); }

static int sext(int v, int n) { return (int)((unsigned)v << (32 - n)) >> (32 - n); }

static int ilog2(unsigned v)
{
    int n = 0;
    while (v >>= 1) n++;
    return n;
}

/* ---- canonical Huffman code books: a table indexed by the next max_len bits ---- */

typedef struct {
    const uint16_t *t;   /* symbol | length << 8 */
    int bits;
} vlc;

static vlc wl_vlc[4], ct_vlc[4], sf_vlc[8], spec_vlc[112], gain_vlc[11], tone_vlc[7];
static uint16_t *vlc_pool;
static float imdct_cos[128][128], pqf_cos[16][16];   /* imdct_cos[k][m]: by input line, then output */
static float sine128[128], sine64[64], sine_tab[2048], hann[256], amp_sf[64];
static float gain_lev[16], gain_inc[31];

static int vlc_size(const uint8_t *cb)
{
    int max = 0;
    for (int b = 1; b <= 12; b++) if (cb[b - 1]) max = b;
    return 1 << max;
}

/* cb: how many codes of each length 1..12; xlat: their symbols in code order */
static void vlc_build(vlc *v, const uint8_t *cb, const uint8_t **xlat, uint16_t **pool)
{
    int max = 0;
    for (int b = 1; b <= 12; b++) if (cb[b - 1]) max = b;
    uint16_t *t = *pool;
    uint32_t code = 0;
    for (int b = 1; b <= 12; b++) {
        for (int k = 0; k < cb[b - 1]; k++) {
            uint32_t lo = code << (max - b), hi = (code + 1) << (max - b);
            for (uint32_t c = lo; c < hi && c < (1u << max); c++) t[c] = (uint16_t)(**xlat | b << 8);
            (*xlat)++;
            code++;
        }
        code <<= 1;
    }
    v->t = t;
    v->bits = max;
    *pool += (size_t)1 << max;
}

static int vlc_get(bits *g, const vlc *v)
{
    if (!v->t) return 0;
    uint16_t e = v->t[peek(g, v->bits)];
    int n = e >> 8;
    g->pos += (size_t)(n ? n : v->bits);
    return e & 0xFF;
}

static bool init_tables(void)
{
    static bool done;
    if (done) return true;
    size_t total = 0;
    for (int i = 0; i < 4; i++) total += (size_t)vlc_size(a3p_wl_cbs + i * 12) + (size_t)vlc_size(a3p_ct_cbs + i * 12);
    for (int i = 0; i < 8; i++) total += (size_t)vlc_size(a3p_sf_cbs + i * 12);
    for (int i = 0; i < 112; i++)
        if (!a3p_spectra_reuse[i]) total += (size_t)vlc_size(a3p_spectra_cbs + i * 12);
    for (int i = 0; i < 11; i++) total += (size_t)vlc_size(a3p_gain_cbs + i * 12);
    for (int i = 0; i < 7; i++) total += (size_t)vlc_size(a3p_tone_cbs + i * 12);
    vlc_pool = calloc(total, sizeof *vlc_pool);
    if (!vlc_pool) return false;
    uint16_t *pool = vlc_pool;
    const uint8_t *x = a3p_wl_ct_xlats;
    for (int i = 0; i < 4; i++) {
        vlc_build(&wl_vlc[i], a3p_wl_cbs + i * 12, &x, &pool);
        vlc_build(&ct_vlc[i], a3p_ct_cbs + i * 12, &x, &pool);
    }
    x = a3p_sf_xlats;
    for (int i = 0; i < 8; i++) vlc_build(&sf_vlc[i], a3p_sf_cbs + i * 12, &x, &pool);
    x = a3p_spectra_xlats;
    for (int i = 0; i < 112; i++) {   /* some tables share an earlier one's book */
        if (!a3p_spectra_reuse[i]) vlc_build(&spec_vlc[i], a3p_spectra_cbs + i * 12, &x, &pool);
        else spec_vlc[i] = spec_vlc[a3p_spectra_reuse[i]];
    }
    x = a3p_gain_xlats;
    for (int i = 0; i < 11; i++) vlc_build(&gain_vlc[i], a3p_gain_cbs + i * 12, &x, &pool);
    x = a3p_tone_xlats;
    for (int i = 0; i < 7; i++) vlc_build(&tone_vlc[i], a3p_tone_cbs + i * 12, &x, &pool);

    /* IMDCT of 128 lines: the middle half of the 256 outputs, x[n] = sum X[k] cos(pi/128 (n + 64.5)(k + 0.5)).
     * The PQF's 16-point transform has the opposite sign (and scales 16-bit full range to 1.0):
     * the MDCT part passes through both, the tones only through the PQF, so only this pairing of
     * signs puts the tones in phase with the rest (checked against FFmpeg's output). */
    for (int m = 0; m < 128; m++)
        for (int k = 0; k < 128; k++) imdct_cos[k][m] = (float)cos(PI / 128 * (m + 64 + 64.5) * (k + 0.5));
    for (int m = 0; m < 16; m++)
        for (int k = 0; k < 16; k++) pqf_cos[m][k] = (float)(-cos(PI / 16 * (m + 8 + 8.5) * (k + 0.5)) * 32.0 / 32768.0);
    for (int i = 0; i < 128; i++) sine128[i] = (float)sin((i + 0.5) * PI / 256);
    for (int i = 0; i < 64; i++) sine64[i] = (float)sin((i + 0.5) * PI / 128);
    for (int i = 0; i < 2048; i++) sine_tab[i] = (float)sin(2 * PI * i / 2048);
    for (int i = 0; i < 256; i++) hann[i] = (float)((1 - cos(2 * PI * i / 256)) * 0.5);
    for (int i = 0; i < 64; i++) amp_sf[i] = (float)pow(2.0, (i - 3) / 4.0);
    /* gain control: level i is 2^(6 - i); the 4-sample ramp to the next level steps by 2^(-d/4) */
    for (int i = 0; i < 16; i++) gain_lev[i] = (float)pow(2.0, 6 - i);
    for (int i = -15; i < 16; i++) gain_inc[i + 15] = (float)pow(2.0, -i / 4.0);
    done = true;
    return true;
}

/* ---- decoder state ---- */

typedef struct {
    int n;           /* gain control points */
    int lev[7], loc[7];
} gain_info;

typedef struct {
    int has_start, has_stop, start, stop;   /* in units of 4 samples */
} envelope;

typedef struct {
    envelope pend, cur;
    int num, first;  /* waves of this subband: a slice of the unit's wave list */
} tone_group;

typedef struct {
    int freq, amp_sf, amp_idx, phase;
} wave;

typedef struct {
    int present, amp_mode, bands, count;
    uint8_t share[SUBBANDS], master[SUBBANDS], invert[SUBBANDS];
    wave w[48];
} tone_frame;

typedef struct {
    int num_coded, fill_mode, split, table_type;
    int wl[32], sf[32], ct[32];
    int16_t spec[2048];
    uint8_t pow[5];
    /* [cur] is this frame, [cur ^ 1] the one before (the overlap needs both) */
    uint8_t wnd[2][SUBBANDS];
    gain_info gain[2][SUBBANDS];
    int gain_bands;
    tone_group tones[2][SUBBANDS];
    float overlap[2048];
    float pqf1[24][8], pqf2[24][8];
    int pqf_pos;
} channel;

struct a3p_dec {
    int channels, cur;
    int nq, nsb, used, coded_sb, mute, full_table;
    uint8_t swap[SUBBANDS], negate[SUBBANDS];
    channel ch[2];
    tone_frame tones[2];
    float spec[2][2048], time[2][2048], pcm[2][2048];
};

a3p_dec *a3p_create(int channels)
{
    if ((channels != 1 && channels != 2) || !init_tables()) return NULL;
    a3p_dec *d = calloc(1, sizeof *d);
    if (d) d->channels = channels;
    return d;
}

void a3p_destroy(a3p_dec *d) { free(d); }

void a3p_reset(a3p_dec *d)
{
    int c = d->channels;
    memset(d, 0, sizeof *d);
    d->channels = c;
}

/* ---- word lengths ---- */

static int coded_units(a3p_dec *d, bits *g, channel *c, int ch)
{
    c->fill_mode = get(g, 2);
    if (!c->fill_mode) {
        c->num_coded = d->nq;
        return 0;
    }
    c->num_coded = get(g, 5);
    if (c->num_coded > d->nq) return -1;
    if (c->fill_mode == 3) c->split = get(g, 2) + (ch << 1) + 1;
    return 0;
}

/* the first three values are the start value, the rest follow the shape per segment */
static void vq_shape(int start, const int8_t *shape, int *dst, int n)
{
    if (!n) return;
    dst[0] = dst[1] = dst[2] = start;
    for (int i = 3; i < n; i++) dst[i] = start - shape[a3p_qu_num_to_seg[i] - 1];
}

static int decode_wordlen(a3p_dec *d, bits *g, int ch)
{
    channel *c = &d->ch[ch], *r = &d->ch[0];
    int weight = 0, i;
    const vlc *v;
    c->fill_mode = 0;
    switch (get(g, 2)) {
    case 0:
        for (i = 0; i < d->nq; i++) c->wl[i] = get(g, 3);
        break;
    case 1:
        if (ch) {
            if (coded_units(d, g, c, ch)) return -1;
            if (c->num_coded) {
                v = &wl_vlc[get(g, 2)];
                for (i = 0; i < c->num_coded; i++) c->wl[i] = (r->wl[i] + vlc_get(g, v)) & 7;
            }
        } else {
            weight = get(g, 2);
            if (coded_units(d, g, c, ch)) return -1;
            if (c->num_coded) {
                int pos = get(g, 5);
                if (pos > c->num_coded) return -1;
                int dbits = get(g, 2), min = get(g, 3);
                for (i = 0; i < pos; i++) c->wl[i] = get(g, 3);
                for (i = pos; i < c->num_coded; i++) c->wl[i] = (min + get(g, dbits)) & 7;
            }
        }
        break;
    case 2:
        if (coded_units(d, g, c, ch)) return -1;
        if (ch && c->num_coded) {
            v = &wl_vlc[get(g, 2)];
            c->wl[0] = (r->wl[0] + vlc_get(g, v)) & 7;
            for (i = 1; i < c->num_coded; i++) {
                int diff = r->wl[i] - r->wl[i - 1];
                c->wl[i] = (c->wl[i - 1] + diff + vlc_get(g, v)) & 7;
            }
        } else if (c->num_coded) {
            int flag = get(g, 1);
            v = &wl_vlc[get(g, 1)];
            int start = get(g, 3);
            vq_shape(start, a3p_wl_shapes + (start * 16 + get(g, 4)) * 9, c->wl, c->num_coded);
            if (!flag) {
                for (i = 0; i < c->num_coded; i++) c->wl[i] = (c->wl[i] + vlc_get(g, v)) & 7;
            } else {
                for (i = 0; i < (c->num_coded & -2); i += 2) {
                    if (get(g, 1)) continue;
                    c->wl[i] = (c->wl[i] + vlc_get(g, v)) & 7;
                    c->wl[i + 1] = (c->wl[i + 1] + vlc_get(g, v)) & 7;
                }
                if (c->num_coded & 1) c->wl[i] = (c->wl[i] + vlc_get(g, v)) & 7;
            }
        }
        break;
    default:
        weight = get(g, 2);
        if (coded_units(d, g, c, ch)) return -1;
        if (c->num_coded) {
            v = &wl_vlc[get(g, 2)];
            c->wl[0] = get(g, 3);
            for (i = 1; i < c->num_coded; i++) c->wl[i] = (c->wl[i - 1] + vlc_get(g, v)) & 7;
        }
        break;
    }
    if (c->fill_mode == 2) {
        for (i = c->num_coded; i < d->nq; i++) c->wl[i] = ch ? get(g, 1) : 1;
    } else if (c->fill_mode == 3) {
        int pos = ch ? c->num_coded + c->split : d->nq - c->split;
        if (pos > 32) pos = 32;
        for (i = c->num_coded; i < pos; i++) c->wl[i] = 1;
    }
    if (weight) {
        const int8_t *w = a3p_wl_weights + (ch * 3 + weight - 1) * 32;
        for (i = 0; i < d->nq; i++) {
            c->wl[i] += w[i];
            if (c->wl[i] < 0 || c->wl[i] > 7) return -1;
        }
    }
    return 0;
}

/* ---- scale factors ---- */

static int decode_sf(a3p_dec *d, bits *g, int ch)
{
    channel *c = &d->ch[ch], *r = &d->ch[0];
    int weight = 0, i, n = d->used;
    const vlc *v;
    switch (get(g, 2)) {
    case 0:
        for (i = 0; i < n; i++) c->sf[i] = get(g, 6);
        break;
    case 1:
        if (ch) {
            v = &sf_vlc[get(g, 2)];
            for (i = 0; i < n; i++) c->sf[i] = (r->sf[i] + vlc_get(g, v)) & 63;
        } else {
            weight = get(g, 2);
            if (weight == 3) {
                int start = get(g, 6);
                vq_shape(start, a3p_sf_shapes + get(g, 6) * 9, c->sf, n);
                int nlong = get(g, 5), dbits = get(g, 2), min = get(g, 4) - 7;
                for (i = 0; i < nlong; i++) c->sf[i] = (c->sf[i] + get(g, 4) - 7) & 63;
                for (i = nlong; i < n; i++) c->sf[i] = (c->sf[i] + min + get(g, dbits)) & 63;
            } else {
                int nlong = get(g, 5), dbits = get(g, 3), min = get(g, 6);
                if (nlong > n || dbits == 7) return -1;
                for (i = 0; i < nlong; i++) c->sf[i] = get(g, 6);
                for (i = nlong; i < n; i++) c->sf[i] = (min + get(g, dbits)) & 63;
            }
        }
        break;
    case 2:
        if (ch) {
            v = &sf_vlc[get(g, 2)];
            c->sf[0] = (r->sf[0] + vlc_get(g, v)) & 63;
            for (i = 1; i < n; i++) {
                int diff = r->sf[i] - r->sf[i - 1];
                c->sf[i] = (c->sf[i - 1] + diff + vlc_get(g, v)) & 63;
            }
        } else {
            v = &sf_vlc[get(g, 2) + 4];
            int start = get(g, 6);
            vq_shape(start, a3p_sf_shapes + get(g, 6) * 9, c->sf, n);
            for (i = 0; i < n; i++) c->sf[i] = (c->sf[i] + sext(vlc_get(g, v), 4)) & 63;
        }
        break;
    default:
        if (ch) {
            for (i = 0; i < n; i++) c->sf[i] = r->sf[i];
        } else {
            weight = get(g, 2);
            int sel = get(g, 2);
            if (weight == 3) {
                v = &sf_vlc[sel + 4];
                int start = get(g, 6);
                vq_shape(start, a3p_sf_shapes + get(g, 6) * 9, c->sf, n);
                int diff = (get(g, 4) + 56) & 63;
                c->sf[0] = (c->sf[0] + diff) & 63;
                for (i = 1; i < n; i++) {
                    diff = (diff + sext(vlc_get(g, v), 4)) & 63;
                    c->sf[i] = (diff + c->sf[i]) & 63;
                }
            } else {
                v = &sf_vlc[sel];
                c->sf[0] = get(g, 6);
                for (i = 1; i < n; i++) c->sf[i] = (c->sf[i - 1] + vlc_get(g, v)) & 63;
            }
        }
        break;
    }
    if (weight && weight < 3) {
        const int8_t *w = a3p_sf_weights + (weight - 1) * 32;
        for (i = 0; i < n; i++) {
            c->sf[i] -= w[i];
            if (c->sf[i] < 0 || c->sf[i] > 63) return -1;
        }
    }
    return 0;
}

/* ---- code table choices ---- */

static int decode_ct(a3p_dec *d, bits *g, int ch)
{
    channel *c = &d->ch[ch], *r = &d->ch[0];
    int mask = d->full_table ? 7 : 3, mode, n = d->used, i;
    c->table_type = get(g, 1);
    mode = get(g, 2);
    if (mode == 3 && !ch) return 0;   /* "difference to the first channel": nothing for the first */
    if (get(g, 1)) {
        n = get(g, 5);
        if (n > d->used) return -1;
    }
    const vlc *v = d->full_table ? &ct_vlc[mode == 3 ? 3 : 1] : &ct_vlc[0];
    const vlc *dv = d->full_table ? &ct_vlc[2] : &ct_vlc[0];
    int pred = 0;
    for (i = 0; i < n; i++) {
        if (c->wl[i]) {
            switch (mode) {
            case 0: c->ct[i] = get(g, d->full_table + 2); break;
            case 1: c->ct[i] = vlc_get(g, v); break;
            case 2:
                c->ct[i] = !i ? vlc_get(g, v) : (pred + vlc_get(g, dv)) & mask;
                pred = c->ct[i];
                break;
            default: c->ct[i] = (r->ct[i] + vlc_get(g, v)) & mask; break;
            }
        } else if (ch && r->wl[i]) {
            c->ct[i] = get(g, 1);   /* 0: copy the first channel's spectrum here */
        }
    }
    return 0;
}

/* ---- spectrum ---- */

static void decode_qu_spectrum(bits *g, int tab, int16_t *out, int n)
{
    const uint8_t *t = a3p_spectra_tabs + tab * 4;
    int group = t[0], ncoef = t[1], nbits = t[2], is_signed = t[3];
    const vlc *v = &spec_vlc[tab];
    for (int pos = 0; pos < n;) {
        if (group != 1 && !get(g, 1)) {   /* a group of zeros */
            pos += group * ncoef;
            continue;
        }
        for (int j = 0; j < group; j++) {
            unsigned val = (unsigned)vlc_get(g, v);
            for (int i = 0; i < ncoef; i++) {
                int cf = (int)(val & ((1u << nbits) - 1));
                if (is_signed) cf = sext(cf, nbits);
                else if (cf && get(g, 1)) cf = -cf;
                if (pos < n) out[pos] = (int16_t)cf;
                pos++;
                val >>= nbits;
            }
        }
    }
}

static void decode_spectrum(a3p_dec *d, bits *g)
{
    for (int ch = 0; ch < d->channels; ch++) {
        channel *c = &d->ch[ch];
        memset(c->spec, 0, sizeof c->spec);
        memset(c->pow, POWER_OFF, sizeof c->pow);
        for (int qu = 0; qu < d->used; qu++) {
            int at = a3p_qu_to_spec_pos[qu], n = a3p_qu_to_spec_pos[qu + 1] - at;
            int wl = c->wl[qu], ct = c->ct[qu];
            if (wl) {
                if (!d->full_table) ct = a3p_ct_restricted_to_full[(c->table_type * 7 + wl - 1) * 4 + ct];
                decode_qu_spectrum(g, (c->table_type * 8 + ct) * 7 + wl - 1, c->spec + at, n);
            } else if (ch && d->ch[0].wl[qu] && !ct) {
                memcpy(c->spec + at, d->ch[0].spec + at, (size_t)n * sizeof *c->spec);
                c->wl[qu] = d->ch[0].wl[qu];
            }
        }
        /* the lowest two units (0-351 Hz) never get noise: no levels unless there are more */
        if (d->used > 2)
            for (int i = 0; i < a3p_sb_to_num_powgrps[d->coded_sb - 1]; i++) c->pow[i] = (uint8_t)get(g, 4);
    }
}

/* all zero: 0; all one: 1 0; else 1 1 and a bit each */
static int subband_flags(bits *g, uint8_t *out, int n)
{
    memset(out, 0, (size_t)n);
    if (!get(g, 1)) return 0;
    if (get(g, 1)) {
        for (int i = 0; i < n; i++) out[i] = (uint8_t)get(g, 1);
    } else {
        memset(out, 1, (size_t)n);
    }
    return 1;
}

/* ---- gain control ---- */

static int gain_npoints(a3p_dec *d, bits *g, int ch, int nsb)
{
    gain_info *dst = d->ch[ch].gain[d->cur], *ref = d->ch[0].gain[d->cur];
    int i;
    switch (get(g, 2)) {
    case 0:
        for (i = 0; i < nsb; i++) dst[i].n = get(g, 3);
        break;
    case 1:
        for (i = 0; i < nsb; i++) dst[i].n = vlc_get(g, &gain_vlc[0]);
        break;
    case 2:
        if (ch) {
            for (i = 0; i < nsb; i++) dst[i].n = (ref[i].n + vlc_get(g, &gain_vlc[1])) & 7;
        } else {
            dst[0].n = vlc_get(g, &gain_vlc[0]);
            for (i = 1; i < nsb; i++) dst[i].n = (dst[i - 1].n + vlc_get(g, &gain_vlc[1])) & 7;
        }
        break;
    default:
        if (ch) {
            for (i = 0; i < nsb; i++) dst[i].n = ref[i].n;
        } else {
            int dbits = get(g, 2), min = get(g, 3);
            for (i = 0; i < nsb; i++) {
                dst[i].n = min + get(g, dbits);
                if (dst[i].n > 7) return -1;
            }
        }
        break;
    }
    return 0;
}

static void lev_from_prev(bits *g, gain_info *dst)
{
    if (dst->n > 0) dst->lev[0] = vlc_get(g, &gain_vlc[2]);
    for (int i = 1; i < dst->n; i++) dst->lev[i] = (dst->lev[i - 1] + vlc_get(g, &gain_vlc[3])) & 15;
}

static void lev_from_ref(gain_info *dst, const gain_info *ref)
{
    for (int i = 0; i < dst->n; i++) dst->lev[i] = i >= ref->n ? 7 : ref->lev[i];
}

static int gain_levels(a3p_dec *d, bits *g, int ch, int nsb)
{
    gain_info *dst = d->ch[ch].gain[d->cur], *ref = d->ch[0].gain[d->cur];
    int sb, i;
    switch (get(g, 2)) {
    case 0:
        for (sb = 0; sb < nsb; sb++)
            for (i = 0; i < dst[sb].n; i++) dst[sb].lev[i] = get(g, 4);
        break;
    case 1:
        if (ch) {
            for (sb = 0; sb < nsb; sb++)
                for (i = 0; i < dst[sb].n; i++) {
                    int delta = vlc_get(g, &gain_vlc[5]);
                    int pred = i >= ref[sb].n ? 7 : ref[sb].lev[i];
                    dst[sb].lev[i] = (pred + delta) & 15;
                }
        } else {
            for (sb = 0; sb < nsb; sb++) lev_from_prev(g, &dst[sb]);
        }
        break;
    case 2:
        if (ch) {
            for (sb = 0; sb < nsb; sb++) {
                if (dst[sb].n <= 0) continue;
                if (get(g, 1)) lev_from_prev(g, &dst[sb]);
                else lev_from_ref(&dst[sb], &ref[sb]);
            }
        } else {
            if (dst[0].n > 0) lev_from_prev(g, &dst[0]);
            for (sb = 1; sb < nsb; sb++)
                for (i = 0; i < dst[sb].n; i++) {
                    int delta = vlc_get(g, &gain_vlc[4]);
                    int pred = i >= dst[sb - 1].n ? 7 : dst[sb - 1].lev[i];
                    dst[sb].lev[i] = (pred + delta) & 15;
                }
        }
        break;
    default:
        if (ch) {
            for (sb = 0; sb < nsb; sb++) lev_from_ref(&dst[sb], &ref[sb]);
        } else {
            int dbits = get(g, 2), min = get(g, 4);
            for (sb = 0; sb < nsb; sb++)
                for (i = 0; i < dst[sb].n; i++) {
                    dst[sb].lev[i] = min + get(g, dbits);
                    if (dst[sb].lev[i] > 15) return -1;
                }
        }
        break;
    }
    return 0;
}

/* locations ascend: after 15 the next is coded relative, with just enough bits to reach 30 */
static void loc_direct(bits *g, gain_info *dst, int i)
{
    if (!i || dst->loc[i - 1] < 15) dst->loc[i] = get(g, 5);
    else if (dst->loc[i - 1] >= 30) dst->loc[i] = 31;
    else dst->loc[i] = dst->loc[i - 1] + get(g, ilog2((unsigned)(30 - dst->loc[i - 1])) + 1) + 1;
}

static void loc_from_prev(bits *g, gain_info *dst)
{
    if (dst->n <= 0) return;
    dst->loc[0] = get(g, 5);
    for (int i = 1; i < dst->n; i++) {   /* the code book follows the curve's direction */
        const vlc *v = dst->lev[i] <= dst->lev[i - 1] ? &gain_vlc[7] : &gain_vlc[9];
        dst->loc[i] = dst->loc[i - 1] + vlc_get(g, v);
    }
}

static int gain_locations(a3p_dec *d, bits *g, int ch, int nsb)
{
    gain_info *all = d->ch[ch].gain[d->cur], *refs = d->ch[0].gain[d->cur];
    int sb, i;
    switch (get(g, 2)) {
    case 0:
        for (sb = 0; sb < nsb; sb++)
            for (i = 0; i < all[sb].n; i++) loc_direct(g, &all[sb], i);
        break;
    case 1:
        if (ch) {
            for (sb = 0; sb < nsb; sb++) {
                gain_info *dst = &all[sb], *ref = &refs[sb];
                if (dst->n <= 0) continue;
                int pred = ref->n > 0 ? ref->loc[0] : 0;
                dst->loc[0] = (pred + vlc_get(g, &gain_vlc[10])) & 31;
                for (i = 1; i < dst->n; i++) {
                    bool beyond = i >= ref->n;
                    if (dst->lev[i] > dst->lev[i - 1]) {
                        if (beyond) dst->loc[i] = dst->loc[i - 1] + vlc_get(g, &gain_vlc[9]);
                        else if (get(g, 1)) loc_direct(g, dst, i);
                        else dst->loc[i] = ref->loc[i];
                    } else {
                        int delta = vlc_get(g, beyond ? &gain_vlc[7] : &gain_vlc[10]);
                        dst->loc[i] = beyond ? dst->loc[i - 1] + delta : (ref->loc[i] + delta) & 31;
                    }
                }
            }
        } else {
            for (sb = 0; sb < nsb; sb++) loc_from_prev(g, &all[sb]);
        }
        break;
    case 2:
        if (ch) {
            for (sb = 0; sb < nsb; sb++) {
                gain_info *dst = &all[sb], *ref = &refs[sb];
                if (dst->n <= 0) continue;
                if (dst->n > ref->n || get(g, 1)) loc_from_prev(g, dst);
                else for (i = 0; i < dst->n; i++) dst->loc[i] = ref->loc[i];
            }
        } else {
            for (i = 0; i < all[0].n; i++) loc_direct(g, &all[0], i);
            for (sb = 1; sb < nsb; sb++) {
                gain_info *dst = &all[sb], *prev = &all[sb - 1];
                if (dst->n <= 0) continue;
                int pred = prev->n > 0 ? prev->loc[0] : 0;
                dst->loc[0] = (pred + vlc_get(g, &gain_vlc[6])) & 31;
                for (i = 1; i < dst->n; i++) {
                    bool beyond = i >= prev->n;
                    int delta = vlc_get(g, &gain_vlc[(dst->lev[i] > dst->lev[i - 1]) * 2 + beyond + 6]);
                    dst->loc[i] = beyond ? dst->loc[i - 1] + delta : (prev->loc[i] + delta) & 31;
                }
            }
        }
        break;
    default:
        if (ch) {
            for (sb = 0; sb < nsb; sb++)
                for (i = 0; i < all[sb].n; i++) {
                    if (i >= refs[sb].n) loc_direct(g, &all[sb], i);
                    else all[sb].loc[i] = refs[sb].loc[i];
                }
        } else {
            int dbits = get(g, 2) + 1, min = get(g, 5);
            for (sb = 0; sb < nsb; sb++)
                for (i = 0; i < all[sb].n; i++) all[sb].loc[i] = min + i + get(g, dbits);
        }
        break;
    }
    for (sb = 0; sb < nsb; sb++)
        for (i = 0; i < all[sb].n; i++)
            if (all[sb].loc[i] < 0 || all[sb].loc[i] > 31 || (i && all[sb].loc[i] <= all[sb].loc[i - 1])) return -1;
    return 0;
}

static int decode_gain(a3p_dec *d, bits *g)
{
    for (int ch = 0; ch < d->channels; ch++) {
        channel *c = &d->ch[ch];
        memset(c->gain[d->cur], 0, sizeof c->gain[d->cur]);
        if (!get(g, 1)) {
            c->gain_bands = 0;
            continue;
        }
        int nsb = get(g, 4) + 1;
        c->gain_bands = get(g, 1) ? get(g, 4) + 1 : nsb;   /* higher bands repeat the last one */
        if (gain_npoints(d, g, ch, nsb) || gain_levels(d, g, ch, nsb) || gain_locations(d, g, ch, nsb)) return -1;
        for (int sb = nsb; sb < c->gain_bands; sb++) c->gain[d->cur][sb] = c->gain[d->cur][sb - 1];
    }
    return 0;
}

/* ---- tones ---- */

static void tones_envelope(a3p_dec *d, bits *g, int ch, const int *has)
{
    tone_group *dst = d->ch[ch].tones[d->cur], *ref = d->ch[0].tones[d->cur];
    int bands = d->tones[d->cur].bands;
    bool copy = ch && get(g, 1);
    for (int sb = 0; sb < bands; sb++) {
        if (!has[sb]) continue;
        if (copy) {
            dst[sb].pend = ref[sb].pend;
            continue;
        }
        dst[sb].pend.has_start = get(g, 1);
        dst[sb].pend.start = dst[sb].pend.has_start ? get(g, 5) : -1;
        dst[sb].pend.has_stop = get(g, 1);
        dst[sb].pend.stop = dst[sb].pend.has_stop ? get(g, 5) : 32;
    }
}

static int tones_count(a3p_dec *d, bits *g, int ch, const int *has)
{
    tone_frame *t = &d->tones[d->cur];
    tone_group *dst = d->ch[ch].tones[d->cur], *ref = d->ch[0].tones[d->cur];
    int mode = get(g, ch + 1), sb;
    for (sb = 0; sb < t->bands; sb++) {
        if (!has[sb]) continue;
        switch (mode) {
        case 0: dst[sb].num = get(g, 4); break;
        case 1: dst[sb].num = vlc_get(g, &tone_vlc[1]); break;
        case 2: dst[sb].num = (ref[sb].num + sext(vlc_get(g, &tone_vlc[2]), 3)) & 15; break;
        default: dst[sb].num = ref[sb].num; break;
        }
    }
    for (sb = 0; sb < t->bands; sb++) {
        if (!has[sb]) continue;
        if (t->count + dst[sb].num > 48) return -1;
        dst[sb].first = t->count;
        t->count += dst[sb].num;
    }
    return 0;
}

static void tones_frequency(a3p_dec *d, bits *g, int ch, const int *has)
{
    tone_frame *t = &d->tones[d->cur];
    tone_group *dst = d->ch[ch].tones[d->cur], *ref = d->ch[0].tones[d->cur];
    bool from_ref = ch && get(g, 1);
    for (int sb = 0; sb < t->bands; sb++) {
        if (!has[sb] || !dst[sb].num) continue;
        wave *w = &t->w[dst[sb].first];
        int n = dst[sb].num;
        if (from_ref) {
            const wave *rw = &t->w[ref[sb].first];
            int rn = ref[sb].num;
            for (int i = 0; i < n; i++) {
                int delta = sext(vlc_get(g, &tone_vlc[6]), 8);
                int pred = i < rn ? rw[i].freq : rn ? rw[rn - 1].freq : 0;
                w[i].freq = (pred + delta) & 0x3FF;
            }
        } else if (n > 1 && get(g, 1)) {   /* descending: each fits in the bits of the one above */
            w[n - 1].freq = get(g, 10);
            for (int i = n - 2; i >= 0; i--) w[i].freq = get(g, ilog2((unsigned)w[i + 1].freq) + 1);
        } else {                            /* ascending: from 512 on, in the bits left to 1023 */
            for (int i = 0; i < n; i++) {
                if (!i || w[i - 1].freq < 512) {
                    w[i].freq = get(g, 10);
                } else {
                    int nb = ilog2((unsigned)(1023 - w[i - 1].freq)) + 1;
                    w[i].freq = get(g, nb) + 1024 - (1 << nb);
                }
            }
        }
    }
}

static void tones_amplitude(a3p_dec *d, bits *g, int ch, const int *has)
{
    tone_frame *t = &d->tones[d->cur];
    tone_group *dst = d->ch[ch].tones[d->cur], *ref = d->ch[0].tones[d->cur];
    int refw[48] = {0}, sb, i;
    if (ch) {   /* each wave's partner in the first channel: the nearest frequency within 8 */
        for (sb = 0; sb < t->bands; sb++) {
            if (!has[sb] || !dst[sb].num) continue;
            const wave *ws = &t->w[dst[sb].first], *wr = &t->w[ref[sb].first];
            for (int j = 0; j < dst[sb].num; j++) {
                int fi = 0, best = 1024;
                for (i = 0; i < ref[sb].num; i++) {
                    int diff = abs(ws[j].freq - wr[i].freq);
                    if (diff < best) { best = diff; fi = i; }
                }
                refw[dst[sb].first + j] = best < 8 ? fi + ref[sb].first : j < ref[sb].num ? j + ref[sb].first : -1;
            }
        }
    }
    int mode = get(g, ch + 1);
    for (sb = 0; sb < t->bands; sb++) {
        if (!has[sb] || (mode != 3 && !dst[sb].num)) continue;
        wave *w = &t->w[dst[sb].first];
        int n = dst[sb].num, *rw = refw + dst[sb].first;
        switch (mode) {
        case 0:
            if (t->amp_mode) for (i = 0; i < n; i++) w[i].amp_sf = get(g, 6);
            else w[0].amp_sf = get(g, 6);
            break;
        case 1:
            if (t->amp_mode) for (i = 0; i < n; i++) w[i].amp_sf = vlc_get(g, &tone_vlc[3]) + 20;
            else w[0].amp_sf = vlc_get(g, &tone_vlc[4]) + 24;
            break;
        case 2:
            for (i = 0; i < n; i++) {
                int delta = sext(vlc_get(g, &tone_vlc[5]), 5);
                int pred = rw[i] >= 0 ? t->w[rw[i]].amp_sf : 34;
                w[i].amp_sf = (pred + delta) & 0x3F;
            }
            break;
        default:
            for (i = 0; i < n; i++) w[i].amp_sf = rw[i] >= 0 ? t->w[rw[i]].amp_sf : 32;
            break;
        }
    }
}

static int decode_tones(a3p_dec *d, bits *g)
{
    tone_frame *t = &d->tones[d->cur];
    int has[SUBBANDS], ch, i;
    for (ch = 0; ch < d->channels; ch++) memset(d->ch[ch].tones[d->cur], 0, sizeof d->ch[ch].tones[d->cur]);
    t->present = get(g, 1);
    if (!t->present) return 0;
    memset(t->w, 0, sizeof t->w);
    t->amp_mode = get(g, 1);
    if (!t->amp_mode) return -1;   /* the other amplitude mode is unknown (FFmpeg lacks it too) */
    t->bands = vlc_get(g, &tone_vlc[0]) + 1;
    if (t->bands > SUBBANDS) return -1;
    if (d->channels == 2) {
        subband_flags(g, t->share, t->bands);
        subband_flags(g, t->master, t->bands);
        subband_flags(g, t->invert, t->bands);
    }
    t->count = 0;
    for (ch = 0; ch < d->channels; ch++) {
        for (i = 0; i < t->bands; i++) has[i] = !ch ? 1 : !t->share[i];
        tones_envelope(d, g, ch, has);
        if (tones_count(d, g, ch, has)) return -1;
        tones_frequency(d, g, ch, has);
        tones_amplitude(d, g, ch, has);
        tone_group *dst = d->ch[ch].tones[d->cur];
        for (int sb = 0; sb < t->bands; sb++) {
            if (!has[sb]) continue;
            for (i = 0; i < dst[sb].num; i++) t->w[dst[sb].first + i].phase = get(g, 5);
        }
    }
    if (d->channels == 2) {
        for (i = 0; i < t->bands; i++) {
            if (t->share[i]) d->ch[1].tones[d->cur][i] = d->ch[0].tones[d->cur][i];
            if (t->master[i]) {
                tone_group x = d->ch[0].tones[d->cur][i];
                d->ch[0].tones[d->cur][i] = d->ch[1].tones[d->cur][i];
                d->ch[1].tones[d->cur][i] = x;
            }
        }
    }
    return 0;
}

static int decode_unit(a3p_dec *d, bits *g)
{
    int ch, i;
    d->nq = get(g, 5) + 1;
    if (d->nq > 28 && d->nq < 32) return -1;
    d->mute = get(g, 1);
    for (ch = 0; ch < d->channels; ch++) {
        memset(d->ch[ch].wl, 0, sizeof d->ch[ch].wl);
        if (decode_wordlen(d, g, ch)) return -1;
    }
    for (i = d->nq - 1; i >= 0; i--)   /* units past the last coded one in either channel are empty */
        if (d->ch[0].wl[i] || (d->channels == 2 && d->ch[1].wl[i])) break;
    d->used = i + 1;
    d->nsb = a3p_qu_to_subband[d->nq - 1] + 1;
    d->coded_sb = d->used ? a3p_qu_to_subband[d->used - 1] + 1 : 0;
    if (d->used) {
        for (ch = 0; ch < d->channels; ch++) {
            memset(d->ch[ch].sf, 0, sizeof d->ch[ch].sf);
            if (decode_sf(d, g, ch)) return -1;
        }
        d->full_table = get(g, 1);
        for (ch = 0; ch < d->channels; ch++) {
            memset(d->ch[ch].ct, 0, sizeof d->ch[ch].ct);
            if (decode_ct(d, g, ch)) return -1;
        }
    }
    decode_spectrum(d, g);
    if (d->channels == 2) {
        subband_flags(g, d->swap, d->coded_sb);
        subband_flags(g, d->negate, d->coded_sb);
    }
    for (ch = 0; ch < d->channels; ch++) subband_flags(g, d->ch[ch].wnd[d->cur], d->nsb);
    if (decode_gain(d, g) || decode_tones(d, g)) return -1;
    if (get(g, 1)) get(g, 8);   /* global noise level and table: not used */
    return 0;
}

/* ---- reconstruction ---- */

/* noise fill for subband sb of channel ch: the level of its group, lowered where gain control
 * boosts, times each unit's quantiser step */
static void power_compensation(a3p_dec *d, int ch, float *sp, int rng, int sb)
{
    int swap = d->channels == 2 && d->swap[sb];
    channel *cs = &d->ch[ch ^ swap], *c = &d->ch[ch];
    int grp = cs->pow[a3p_sb_to_powgrp[sb]];
    if (grp == POWER_OFF) return;
    float noise[SB_LINES];
    for (int i = 0; i < SB_LINES; i++) noise[i] = a3p_noise_tab[(rng + i) & 0x3FF];
    const gain_info *g1 = &cs->gain[d->cur][sb], *g2 = &cs->gain[d->cur ^ 1][sb];
    int gl = g1->n > 0 ? 6 - g1->lev[0] : 0, gcv = 0;
    for (int i = 0; i < g2->n; i++) if (gl - (g2->lev[i] - 6) > gcv) gcv = gl - (g2->lev[i] - 6);
    for (int i = 0; i < g1->n; i++) if (6 - g1->lev[i] > gcv) gcv = 6 - g1->lev[i];
    float level = a3p_pwc_levs[grp] / (float)(1 << gcv);
    for (int qu = a3p_sb_to_qu[sb] + (sb ? 0 : 2); qu < a3p_sb_to_qu[sb + 1]; qu++) {
        if (c->wl[qu] <= 0) continue;
        float q = a3p_sf_tab[c->sf[qu]] * a3p_mant_tab[c->wl[qu]] / (float)(1 << c->wl[qu]) * level;
        float *dst = sp + a3p_qu_to_spec_pos[qu];
        int n = a3p_qu_to_spec_pos[qu + 1] - a3p_qu_to_spec_pos[qu];
        for (int i = 0; i < n; i++) dst[i] += noise[i] * q;
    }
}

static void residual(a3p_dec *d)
{
    int sb_rng[SUBBANDS] = {0}, rng = 0, ch, qu, sb, i;
    if (d->mute) {
        memset(d->spec, 0, sizeof d->spec);
        return;
    }
    for (qu = 0; qu < d->used; qu++) rng += d->ch[0].sf[qu] + d->ch[1].sf[qu];
    for (sb = 0; sb < d->coded_sb; sb++, rng += 128) sb_rng[sb] = rng & 0x3FC;
    for (ch = 0; ch < d->channels; ch++) {
        channel *c = &d->ch[ch];
        float *out = d->spec[ch];
        memset(out, 0, sizeof d->spec[ch]);
        for (qu = 0; qu < d->used; qu++) {
            if (c->wl[qu] <= 0) continue;
            int at = a3p_qu_to_spec_pos[qu], n = a3p_qu_to_spec_pos[qu + 1] - at;
            float q = a3p_sf_tab[c->sf[qu]] * a3p_mant_tab[c->wl[qu]];
            for (i = 0; i < n; i++) out[at + i] = c->spec[at + i] * q;
        }
        for (sb = 0; sb < d->coded_sb; sb++) power_compensation(d, ch, out, sb_rng[sb], sb);
    }
    if (d->channels == 2) {
        for (sb = 0; sb < d->coded_sb; sb++) {
            float *a = d->spec[0] + sb * SB_LINES, *b = d->spec[1] + sb * SB_LINES;
            if (d->swap[sb])
                for (i = 0; i < SB_LINES; i++) { float x = a[i]; a[i] = b[i]; b[i] = x; }
            if (d->negate[sb])
                for (i = 0; i < SB_LINES; i++) b[i] = -b[i];
        }
    }
}

/* 128 lines to 256 windowed samples. Odd subbands are spectrally reversed (the PQF mirrors
 * them). The steep window is a 128-point sine between 32 zeros and 32 ones. */
static void imdct(float *in, float *out, int wind, int sb)
{
    float half[128] = {0};
    if (sb & 1)
        for (int i = 0; i < 64; i++) { float x = in[i]; in[i] = in[127 - i]; in[127 - i] = x; }
    /* line by line into all 128 sums: each sum still adds its terms in the order k = 0..127, so the
       result is the same to the bit, but the inner loop runs over the outputs, which the compiler
       vectorises; the lines that are zero (many, in the upper subbands) add nothing and are skipped */
    for (int k = 0; k < 128; k++) {
        const float *c = imdct_cos[k];
        float x = in[k];
        if (x == 0) continue;
        for (int m = 0; m < 128; m++) half[m] += x * c[m];
    }
    for (int m = 0; m < 128; m++) out[64 + m] = half[m];
    for (int k = 0; k < 64; k++) {
        out[k] = -out[127 - k];
        out[255 - k] = out[128 + k];
    }
    if (wind & 2) {
        memset(out, 0, 32 * sizeof *out);
        for (int i = 0; i < 64; i++) out[32 + i] *= sine64[i];
    } else {
        for (int i = 0; i < 128; i++) out[i] *= sine128[i];
    }
    if (wind & 1) {
        for (int i = 0; i < 64; i++) out[160 + i] *= sine64[63 - i];
        memset(out + 224, 0, 32 * sizeof *out);
    } else {
        for (int i = 0; i < 128; i++) out[128 + i] *= sine128[127 - i];
    }
}

/* overlap-add with the previous frame's second half, undoing the encoder's gain control: the
 * current frame's points scale and ramp, the next frame's first level scales the new half */
static void gain_compensation(const float *in, float *prev, const gain_info *now, const gain_info *next, float *out)
{
    float scale = next->n ? gain_lev[next->lev[0]] : 1.0f;
    int pos = 0;
    for (int i = 0; i < now->n; i++) {
        int last = now->loc[i] << 2;
        float lev = gain_lev[now->lev[i]];
        float inc = gain_inc[(i + 1 < now->n ? now->lev[i + 1] : 6) - now->lev[i] + 15];
        for (; pos < last; pos++) out[pos] = (in[pos] * scale + prev[pos]) * lev;
        for (; pos < last + 4; pos++) {
            out[pos] = (in[pos] * scale + prev[pos]) * lev;
            lev *= inc;
        }
    }
    for (; pos < SB_LINES; pos++) out[pos] = in[pos] * scale + prev[pos];
    memcpy(prev, in + SB_LINES, SB_LINES * sizeof *prev);
}

/* reg: 128 for the half overlapping from the previous frame, 0 for this frame's */
static void waves_synth(const tone_frame *t, const tone_group *grp, const envelope *env, int invert, int reg, float *out)
{
    for (int wn = 0; wn < grp->num; wn++) {
        const wave *w = &t->w[grp->first + wn];
        float amp = amp_sf[w->amp_sf] * (!t->amp_mode ? (w->amp_idx + 1) / 15.13f : 1.0f);
        int inc = w->freq;
        int pos = (((w->phase & 0x1F) << 6) - (reg ^ 128) * inc) & 2047;
        for (int i = 0; i < SB_LINES; i++) {
            out[i] += sine_tab[pos] * amp;
            pos = (pos + inc) & 2047;
        }
    }
    if (invert)
        for (int i = 0; i < SB_LINES; i++) out[i] = -out[i];
    if (env->has_start) {   /* fade in over 4 samples */
        int pos = (env->start << 2) - reg;
        if (pos > 0 && pos <= SB_LINES) {
            memset(out, 0, (size_t)pos * sizeof *out);
            if (!env->has_stop || env->start != env->stop) {
                out[pos] *= hann[0];
                out[pos + 1] *= hann[32];
                out[pos + 2] *= hann[64];
                out[pos + 3] *= hann[96];
            }
        }
    }
    if (env->has_stop) {    /* fade out over 4 samples */
        int pos = ((env->stop + 1) << 2) - reg;
        if (pos > 0 && pos <= SB_LINES) {
            out[pos - 4] *= hann[96];
            out[pos - 3] *= hann[64];
            out[pos - 2] *= hann[32];
            out[pos - 1] *= hann[0];
            memset(out + pos, 0, (size_t)(SB_LINES - pos) * sizeof *out);
        }
    }
}

static void tones(a3p_dec *d, int ch, int sb, float *out)
{
    float w1[SB_LINES + 4] = {0}, w2[SB_LINES + 4] = {0};   /* + 4: a fade-in at 128 */
    tone_group *now = &d->ch[ch].tones[d->cur ^ 1][sb], *next = &d->ch[ch].tones[d->cur][sb];
    const tone_frame *tnow = &d->tones[d->cur ^ 1], *tnext = &d->tones[d->cur];
    /* the full envelope of this frame from what both frames sent */
    if (next->pend.has_start && next->pend.start < next->pend.stop) {
        next->cur.has_start = 1;
        next->cur.start = next->pend.start + 32;
    } else if (now->pend.has_start) {
        next->cur.has_start = 1;
        next->cur.start = now->pend.start;
    } else {
        next->cur.has_start = 0;
        next->cur.start = 0;
    }
    if (now->pend.has_stop && now->pend.stop >= next->cur.start) {
        next->cur.has_stop = 1;
        next->cur.stop = now->pend.stop;
    } else if (next->pend.has_stop) {
        next->cur.has_stop = 1;
        next->cur.stop = next->pend.stop + 32;
    } else {
        next->cur.has_stop = 0;
        next->cur.stop = 64;
    }
    bool r1 = now->cur.stop >= 32, r2 = next->cur.start < 32;
    if (now->num && r1) waves_synth(tnow, now, &now->cur, tnow->invert[sb] & ch, 128, w1);
    if (next->num && r2) waves_synth(tnext, next, &next->cur, tnext->invert[sb] & ch, 0, w2);
    bool fade1, fade2;
    if (now->num && next->num && r1 && r2) {
        fade1 = fade2 = true;
    } else {
        fade1 = now->num && !now->cur.has_stop;
        fade2 = next->num && !next->cur.has_start;
    }
    for (int i = 0; i < SB_LINES; i++) {
        if (fade1) w1[i] *= hann[128 + i];
        if (fade2) w2[i] *= hann[i];
        out[i] += w1[i] + w2[i];
    }
}

/* 16 subbands of 128 samples to 2048: per output block a 16-point transform into a 24-deep
 * history, then the 384-tap prototype over it */
static void ipqf(channel *c, const float *in, float *out)
{
    float x[16], y[16];
    for (int s = 0; s < SB_LINES; s++) {
        for (int sb = 0; sb < SUBBANDS; sb++) x[sb] = in[sb * SB_LINES + s];
        for (int m = 0; m < 16; m++) {
            float v = 0;
            for (int k = 0; k < 16; k++) v += x[k] * pqf_cos[m][k];
            y[m] = v;
        }
        for (int i = 0; i < 8; i++) {
            c->pqf1[c->pqf_pos][i] = y[i + 8];
            c->pqf2[c->pqf_pos][i] = y[7 - i];
        }
        float *o = out + s * 16;
        for (int i = 0; i < 16; i++) o[i] = 0;
        int p = c->pqf_pos;
        for (int t = 0; t < 12; t++) {
            int q = (p + 1) % 24;
            const float *c1 = a3p_ipqf_c1 + t * 16, *c2 = a3p_ipqf_c2 + t * 16;
            for (int i = 0; i < 8; i++) {
                o[i] += c->pqf1[p][i] * c1[i] + c->pqf2[q][i] * c2[i];
                o[i + 8] += c->pqf1[p][7 - i] * c1[i + 8] + c->pqf2[q][7 - i] * c2[i + 8];
            }
            p = (q + 1) % 24;
        }
        c->pqf_pos = (c->pqf_pos + 23) % 24;
    }
}

static void reconstruct(a3p_dec *d)
{
    float buf[256];
    for (int ch = 0; ch < d->channels; ch++) {
        channel *c = &d->ch[ch];
        for (int sb = 0; sb < d->nsb; sb++) {
            imdct(d->spec[ch] + sb * SB_LINES, buf, (c->wnd[d->cur ^ 1][sb] << 1) + c->wnd[d->cur][sb], sb);
            gain_compensation(buf, c->overlap + sb * SB_LINES, &c->gain[d->cur ^ 1][sb], &c->gain[d->cur][sb],
                              d->time[ch] + sb * SB_LINES);
        }
        size_t rest = (size_t)(SUBBANDS - d->nsb) * SB_LINES * sizeof(float);
        memset(c->overlap + d->nsb * SB_LINES, 0, rest);
        memset(d->time[ch] + d->nsb * SB_LINES, 0, rest);
        if (d->tones[d->cur].present || d->tones[d->cur ^ 1].present)
            for (int sb = 0; sb < d->nsb; sb++)
                if (c->tones[d->cur][sb].num || c->tones[d->cur ^ 1][sb].num) tones(d, ch, sb, d->time[ch] + sb * SB_LINES);
        ipqf(c, d->time[ch], d->pcm[ch]);
    }
    d->cur ^= 1;
}

int a3p_decode(a3p_dec *d, const uint8_t *frame, size_t len, int16_t *out)
{
    bits g = {frame, len, 0};
    int units = 0, n = d->channels;
    memset(out, 0, (size_t)A3P_FRAME_SAMPLES * (size_t)n * sizeof *out);
    if (get(&g, 1)) return -1;   /* a frame starts with a 0 bit */
    while (left(&g) >= 2) {
        int type = get(&g, 2);
        if (type == 3) break;
        if (type != n - 1 || units) return -1;   /* one mono or one stereo unit */
        if (decode_unit(d, &g)) return -1;
        residual(d);
        reconstruct(d);
        units++;
    }
    if (!units) return -1;
    for (int i = 0; i < A3P_FRAME_SAMPLES; i++)
        for (int ch = 0; ch < n; ch++) {
            float v = d->pcm[ch][i] * 32768.0f;
            out[i * n + ch] = (int16_t)(v >= 32767.0f ? 32767 : v <= -32768.0f ? -32768 : lrintf(v));
        }
    return 0;
}
