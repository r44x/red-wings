/* The movie formats: the H.264 decoder on streams built here by a small CABAC encoder (the
   arithmetic encoder of ITU-T H.264 9.3.4), and the PSMF demuxer on a hand-built file. A 32x32
   picture of four macroblocks: I_PCM ones with known samples, Intra_16x16 DC ones predicted from
   them, then P pictures of P_Skip and of a 16x16 partition with a motion vector. No game data. */
#include "test.h"

#include "formats/h264.h"
#include "formats/psmf.h"

#include <stddef.h>
#include <stdint.h>

#include "formats/h264_cabac.inc"

/* ---- bits and NAL units ---- */

typedef struct { uint8_t b[8192]; size_t bits; } bw;

static void put(bw *w, uint32_t v, int n)
{
    while (n-- > 0) {
        if ((v >> n) & 1) w->b[w->bits >> 3] |= (uint8_t)(0x80 >> (w->bits & 7));
        w->bits++;
    }
}

static void put_ue(bw *w, uint32_t v)
{
    int len = 0;
    while ((v + 1) >> (len + 1)) len++;
    put(w, 0, len);
    put(w, v + 1, len + 1);
}

static void put_se(bw *w, int v) { put_ue(w, v > 0 ? (uint32_t)(2 * v - 1) : (uint32_t)(-2 * v)); }

static void align(bw *w, int one) { while (w->bits & 7) put(w, (uint32_t)one, 1); }

/* appends start code, header and the RBSP with emulation prevention bytes */
static void nal(uint8_t *out, size_t *n, int ref_idc, int type, const bw *w)
{
    size_t len = (w->bits + 7) / 8;
    int zeros = 0;
    out[(*n)++] = 0; out[(*n)++] = 0; out[(*n)++] = 0; out[(*n)++] = 1;
    out[(*n)++] = (uint8_t)(ref_idc << 5 | type);
    for (size_t i = 0; i < len; i++) {
        if (zeros >= 2 && w->b[i] <= 3) { out[(*n)++] = 3; zeros = 0; }
        out[(*n)++] = w->b[i];
        zeros = w->b[i] == 0 ? zeros + 1 : 0;
    }
}

/* ---- the CABAC encoder (9.3.4.2 to 9.3.4.5) ---- */

typedef struct {
    bw *w;
    uint32_t low, range;
    int first, outstanding;
    uint8_t st[277], mps[277];
} enc;

static void enc_init(enc *e, bw *w, int col, int qp)
{
    e->w = w;
    e->low = 0;
    e->range = 510;
    e->first = 1;
    e->outstanding = 0;
    for (int i = 0; i < 277; i++) {
        int pre = ((cabac_mn[col][i][0] * qp) >> 4) + cabac_mn[col][i][1];
        pre = pre < 1 ? 1 : pre > 126 ? 126 : pre;
        if (pre <= 63) { e->st[i] = (uint8_t)(63 - pre); e->mps[i] = 0; }
        else { e->st[i] = (uint8_t)(pre - 64); e->mps[i] = 1; }
    }
}

static void put_bit(enc *e, int b)
{
    if (e->first) e->first = 0;
    else put(e->w, (uint32_t)b, 1);
    for (; e->outstanding > 0; e->outstanding--) put(e->w, (uint32_t)!b, 1);
}

static void renorm(enc *e)
{
    while (e->range < 256) {
        if (e->low < 256) put_bit(e, 0);
        else if (e->low >= 512) { e->low -= 512; put_bit(e, 1); }
        else { e->low -= 256; e->outstanding++; }
        e->range <<= 1;
        e->low <<= 1;
    }
}

static void enc_bin(enc *e, int ci, int bin)
{
    uint32_t lps = range_lps[e->st[ci]][(e->range >> 6) & 3];
    e->range -= lps;
    if (bin != e->mps[ci]) {
        e->low += e->range;
        e->range = lps;
        if (e->st[ci] == 0) e->mps[ci] = (uint8_t)(1 - e->mps[ci]);
        e->st[ci] = trans_lps[e->st[ci]];
    } else if (e->st[ci] < 62) {
        e->st[ci]++;
    }
    renorm(e);
}

static void enc_bypass(enc *e, int bin)
{
    e->low <<= 1;
    if (bin) e->low += e->range;
    if (e->low >= 1024) { put_bit(e, 1); e->low -= 1024; }
    else if (e->low < 512) put_bit(e, 0);
    else { e->low -= 512; e->outstanding++; }
}

static void enc_terminate(enc *e, int bin)
{
    e->range -= 2;
    if (!bin) { renorm(e); return; }
    e->low += e->range;   /* EncodeFlush */
    e->range = 2;
    renorm(e);
    put_bit(e, (e->low >> 9) & 1);
    put(e->w, ((e->low >> 7) & 3) | 1, 2);
}

/* ---- the stream ---- */

static uint8_t pcm_y(int mb, int x, int y) { return (uint8_t)(mb * 60 + x * 7 + y * 13); }
static uint8_t pcm_c(int mb, int c, int x, int y) { return (uint8_t)(40 + mb * 30 + c * 50 + x * 9 + y * 5); }

static void parameter_sets(uint8_t *out, size_t *n)
{
    bw w;
    memset(&w, 0, sizeof w);
    put(&w, 77, 8); put(&w, 0, 8); put(&w, 21, 8);   /* Main profile, level 2.1 */
    put_ue(&w, 0);                                     /* seq_parameter_set_id */
    put_ue(&w, 0);                                     /* log2_max_frame_num_minus4 */
    put_ue(&w, 2);                                     /* pic_order_cnt_type */
    put_ue(&w, 1);                                     /* num_ref_frames */
    put(&w, 0, 1);
    put_ue(&w, 1); put_ue(&w, 1);                      /* 2 x 2 macroblocks */
    put(&w, 1, 1); put(&w, 1, 1); put(&w, 0, 1); put(&w, 0, 1);   /* frame_mbs_only, direct_8x8, crop, vui */
    put(&w, 1, 1);
    align(&w, 0);
    nal(out, n, 3, 7, &w);
    memset(&w, 0, sizeof w);
    put_ue(&w, 0); put_ue(&w, 0);
    put(&w, 1, 1); put(&w, 0, 1);                      /* CABAC, no pic_order_present */
    put_ue(&w, 0); put_ue(&w, 0); put_ue(&w, 0);       /* slice groups, num_ref_idx l0, l1 */
    put(&w, 0, 1); put(&w, 0, 2);                      /* no weighted prediction */
    put_se(&w, 0); put_se(&w, 0); put_se(&w, 0);       /* init qp 26, qs, chroma offset */
    put(&w, 1, 1); put(&w, 0, 1); put(&w, 0, 1);       /* deblocking control present */
    put(&w, 1, 1);
    align(&w, 0);
    nal(out, n, 3, 8, &w);
}

static void pcm(enc *e, int mb)
{
    align(e->w, 0);
    for (int y = 0; y < 16; y++)
        for (int x = 0; x < 16; x++) put(e->w, pcm_y(mb, x, y), 8);
    for (int c = 0; c < 2; c++)
        for (int y = 0; y < 8; y++)
            for (int x = 0; x < 8; x++) put(e->w, pcm_c(mb, c, x, y), 8);
    bw *w = e->w;
    memset(e, 0, offsetof(enc, st));   /* the engine restarts, the contexts stay */
    e->w = w;
    e->range = 510;
    e->first = 1;
}

/* Intra_16x16 DC, no residual: mb_type I_16x16_2_0_0 with the given first-bin context */
static void i16_dc(enc *e, int type_ctx)
{
    enc_bin(e, type_ctx, 1);
    enc_terminate(e, 0);
    enc_bin(e, 6, 0); enc_bin(e, 7, 0);   /* no luma AC, no chroma */
    enc_bin(e, 9, 1); enc_bin(e, 10, 0);  /* prediction mode 2 */
    enc_bin(e, 64, 0);                    /* intra_chroma_pred_mode DC */
    enc_bin(e, 60, 0);                    /* mb_qp_delta 0 */
    enc_bin(e, 88, 0);                    /* luma DC coded_block_flag 0 (both neighbours count 1) */
}

static void slice_header(bw *w, int idr, int type, int frame_num)
{
    put_ue(w, 0);                         /* first_mb_in_slice */
    put_ue(w, (uint32_t)type);
    put_ue(w, 0);
    put(w, (uint32_t)frame_num, 4);
    if (idr) put_ue(w, 0);
    if (type == 5) { put(w, 0, 1); put(w, 0, 1); }   /* no num_ref_idx override, no reordering */
    if (idr) put(w, 0, 2); else put(w, 0, 1);         /* dec_ref_pic_marking */
    if (type == 5) put_ue(w, 0);                       /* cabac_init_idc */
    put_se(w, 0);                                      /* slice_qp_delta: QP 26 */
    put_ue(w, 1);                                      /* deblocking off: exact samples */
    align(w, 1);
}

static void put_mvd(enc *e, int base, int v)
{
    int a = v < 0 ? -v : v;
    enc_bin(e, base, a != 0);
    if (!a) return;
    for (int k = 1; k < 9; k++) {
        enc_bin(e, base + (k >= 4 ? 6 : k + 2), k < a);
        if (k >= a) break;
    }
    enc_bypass(e, v < 0);   /* |mvd| < 9: no suffix */
}

static void test_h264(void)
{
    static uint8_t s[16384];
    size_t n = 0;
    bw w;
    enc e;
    parameter_sets(s, &n);

    /* IDR: PCM, DC from the left, DC from above, PCM */
    memset(&w, 0, sizeof w);
    slice_header(&w, 1, 7, 0);
    enc_init(&e, &w, 0, 26);
    enc_bin(&e, 3, 1); enc_terminate(&e, 1); pcm(&e, 0); enc_terminate(&e, 0);
    i16_dc(&e, 4); enc_terminate(&e, 0);
    i16_dc(&e, 4); enc_terminate(&e, 0);
    enc_bin(&e, 5, 1); enc_terminate(&e, 1); pcm(&e, 3); enc_terminate(&e, 1);
    align(&w, 0);
    nal(s, &n, 3, 5, &w);

    h264_dec *d = h264_create();
    CHECK(d != NULL);
    CHECK(h264_decode(d, s, n) == 1);
    int pw = 0, ph = 0, ys = 0, cs = 0;
    CHECK(h264_picture_size(d, &pw, &ph) && pw == 32 && ph == 32);
    const uint8_t *Y = h264_plane(d, 0, &ys), *U = h264_plane(d, 1, &cs), *V = h264_plane(d, 2, &cs);
    uint8_t ref_y[32 * 32], ref_c[2][16 * 16];
    int bad = 0;
    for (int y = 0; y < 16; y++) {
        for (int x = 0; x < 16; x++) {
            bad += Y[y * ys + x] != pcm_y(0, x, y);
            bad += Y[(16 + y) * ys + 16 + x] != pcm_y(3, x, y);
        }
    }
    for (int y = 0; y < 8; y++) {
        for (int x = 0; x < 8; x++) {
            bad += U[y * cs + x] != pcm_c(0, 0, x, y) || V[y * cs + x] != pcm_c(0, 1, x, y);
            bad += U[(8 + y) * cs + 8 + x] != pcm_c(3, 0, x, y) || V[(8 + y) * cs + 8 + x] != pcm_c(3, 1, x, y);
        }
    }
    CHECK(bad == 0);
    {   /* macroblock 1: DC of the PCM's right column; 2: of its bottom row (8.3.2.2.3, 8.3.3.1) */
        int sl = 0, st = 0;
        for (int k = 0; k < 16; k++) { sl += pcm_y(0, 15, k); st += pcm_y(0, k, 15); }
        bad = 0;
        for (int y = 0; y < 16; y++) {
            for (int x = 0; x < 16; x++) {
                bad += Y[y * ys + 16 + x] != (sl + 8) >> 4;
                bad += Y[(16 + y) * ys + x] != (st + 8) >> 4;
            }
        }
        CHECK(bad == 0);
        for (int c = 0; c < 2; c++) {
            const uint8_t *P = c ? V : U;
            bad = 0;
            for (int by = 0; by < 2; by++) {
                for (int bx = 0; bx < 2; bx++) {
                    int l = 0, t = 0;
                    for (int k = 0; k < 4; k++) { l += pcm_c(0, c, 7, by * 4 + k); t += pcm_c(0, c, bx * 4 + k, 7); }
                    for (int y = 0; y < 4; y++) {
                        for (int x = 0; x < 4; x++) {
                            bad += P[(by * 4 + y) * cs + 8 + bx * 4 + x] != (l + 2) >> 2;
                            bad += P[(8 + by * 4 + y) * cs + bx * 4 + x] != (t + 2) >> 2;
                        }
                    }
                }
            }
            CHECK(bad == 0);
        }
    }
    for (int y = 0; y < 32; y++) memcpy(ref_y + y * 32, Y + y * ys, 32);
    for (int y = 0; y < 16; y++) { memcpy(ref_c[0] + y * 16, U + y * cs, 16); memcpy(ref_c[1] + y * 16, V + y * cs, 16); }

    /* P picture of four P_Skip: a copy */
    n = 0;
    memset(&w, 0, sizeof w);
    slice_header(&w, 0, 5, 1);
    enc_init(&e, &w, 1, 26);
    for (int k = 0; k < 4; k++) { enc_bin(&e, 11, 1); enc_terminate(&e, k == 3); }
    align(&w, 0);
    nal(s, &n, 2, 1, &w);
    CHECK(h264_decode(d, s, n) == 1);
    Y = h264_plane(d, 0, &ys);
    U = h264_plane(d, 1, &cs);
    bad = 0;
    for (int y = 0; y < 32; y++) bad += memcmp(Y + y * ys, ref_y + y * 32, 32) != 0;
    for (int y = 0; y < 16; y++) bad += memcmp(U + y * cs, ref_c[0] + y * 16, 16) != 0;
    CHECK(bad == 0);

    /* P picture: macroblock 0 is P_L0_16x16 with mvd (8, -4), 2 samples right and 1 up; the
       others are P_Skip with zero vectors (1: B not available, 2: A not available, 3: A's
       vector is zero) */
    n = 0;
    memset(&w, 0, sizeof w);
    slice_header(&w, 0, 5, 2);
    enc_init(&e, &w, 1, 26);
    enc_bin(&e, 11, 0);
    enc_bin(&e, 14, 0); enc_bin(&e, 15, 0); enc_bin(&e, 16, 0);   /* P_L0_16x16 */
    put_mvd(&e, 40, 8);
    put_mvd(&e, 47, -4);
    enc_bin(&e, 73, 0); enc_bin(&e, 74, 0); enc_bin(&e, 75, 0); enc_bin(&e, 76, 0);   /* cbp 0 */
    enc_bin(&e, 77, 0);
    enc_terminate(&e, 0);
    for (int k = 1; k < 4; k++) { enc_bin(&e, 11 + (k == 3 ? 0 : 1), 1); enc_terminate(&e, k == 3); }
    align(&w, 0);
    nal(s, &n, 2, 1, &w);
    CHECK(h264_decode(d, s, n) == 1);
    Y = h264_plane(d, 0, &ys);
    U = h264_plane(d, 1, &cs);
    V = h264_plane(d, 2, &cs);
    bad = 0;
    for (int y = 0; y < 32; y++) {
        for (int x = 0; x < 32; x++) {
            int want = ref_y[y * 32 + x];
            if (x < 16 && y < 16) {
                int sx = x + 2, sy = y - 1;
                want = ref_y[(sy < 0 ? 0 : sy) * 32 + sx];
            }
            bad += Y[y * ys + x] != want;
        }
    }
    CHECK(bad == 0);
    for (int c = 0; c < 2; c++) {   /* chroma: 1 sample right, half a sample up (8-229) */
        const uint8_t *P = c ? V : U;
        bad = 0;
        for (int y = 0; y < 8; y++) {
            for (int x = 0; x < 8; x++) {
                int a = ref_c[c][(y - 1 < 0 ? 0 : y - 1) * 16 + x + 1], b = ref_c[c][y * 16 + x + 1];
                bad += P[y * cs + x] != (32 * a + 32 * b + 32) >> 6;
            }
        }
        CHECK(bad == 0);
    }
    {
        uint8_t rgba[32 * 32 * 4];
        h264_to_rgba(d, rgba, 32 * 4);
        CHECK(rgba[3] == 255);
    }
    h264_destroy(d);
}

static void test_psmf(void)
{
    static uint8_t f[0x1000];
    static const uint8_t es[] = { 0, 0, 0, 1, 9, 0x10, 0, 0, 1, 0x67, 0xAA, 0, 0, 0, 1, 9, 0x10, 0, 0, 1, 0x65, 0xBB };
    size_t i = 0x800;
    memcpy(f, "PSMF0015", 8);
    f[8] = 0; f[9] = 0; f[10] = 0x08; f[11] = 0;   /* the stream at 0x800 */
    /* pack header (MPEG-2: 14 bytes, no stuffing) */
    f[i] = 0; f[i + 1] = 0; f[i + 2] = 1; f[i + 3] = 0xBA; f[i + 13] = 0xF8;
    i += 14;
    for (int part = 0; part < 2; part++) {   /* the stream split over two PES packets */
        size_t len = part ? sizeof es - 10 : 10, hl = part ? 0 : 5;
        f[i] = 0; f[i + 1] = 0; f[i + 2] = 1; f[i + 3] = 0xE0;
        f[i + 4] = 0; f[i + 5] = (uint8_t)(3 + hl + len);
        f[i + 6] = 0x81; f[i + 7] = part ? 0 : 0x80; f[i + 8] = (uint8_t)hl;
        if (!part) {   /* PTS 90000 = 0x15F90 */
            f[i + 9] = 0x21; f[i + 10] = 0x00; f[i + 11] = 0x05; f[i + 12] = 0xBF; f[i + 13] = 0x21;
        }
        memcpy(f + i + 9 + hl, es + (part ? 10 : 0), len);
        i += 9 + hl + len;
    }
    f[i] = 0; f[i + 1] = 0; f[i + 2] = 1; f[i + 3] = 0xBD; f[i + 4] = 0; f[i + 5] = 2;   /* audio, empty */
    i += 8;
    for (int part = 0; part < 2; part++) {   /* audio: a frame split over two packets, after a 4-byte prefix */
        static const uint8_t frame[] = { 0x0F, 0xD0, 0x28, 0x00, 0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8 };
        size_t len = part ? 6 : 10;
        f[i] = 0; f[i + 1] = 0; f[i + 2] = 1; f[i + 3] = 0xBD;
        f[i + 4] = 0; f[i + 5] = (uint8_t)(3 + 4 + len);
        f[i + 6] = 0x81; f[i + 7] = 0; f[i + 8] = 0;
        f[i + 9] = 0; f[i + 10] = 0; f[i + 11] = 0; f[i + 12] = part ? 6 : 0;
        memcpy(f + i + 13, frame + (part ? 10 : 0), len);
        i += 13 + len;
    }
    f[i] = 0; f[i + 1] = 0; f[i + 2] = 1; f[i + 3] = 0xB9;
    psmf_video v;
    CHECK(psmf_demux(f, i + 4, &v) == 0);
    CHECK(v.es_len == sizeof es && memcmp(v.es, es, sizeof es) == 0);
    CHECK(v.n_au == 2 && v.au[0] == 0 && v.au[1] == 11 && v.au[2] == sizeof es);
    CHECK(v.first_pts == 90000);
    CHECK(v.audio_packets == 3);
    CHECK(v.audio_len == 16 && v.audio[0] == 0x0F && v.audio[1] == 0xD0 && v.audio[8] == 1 && v.audio[15] == 8);
    psmf_free(&v);
    CHECK(psmf_demux((const uint8_t *)"PSMX0015........", 16, &v) != 0);
}

int main(void)
{
    test_h264();
    test_psmf();
    TEST_DONE();
}
