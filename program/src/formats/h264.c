/* H.264 decoder for the PSP movies, written from ITU-T Rec. H.264 (05/2003). See h264.h for what
 * it covers. Equation and clause numbers below refer to that edition. */
#include "formats/h264.h"

#include <stdlib.h>
#include <string.h>

#include "core/log.h"

#include "formats/h264_cabac.inc"

/* ---- tables ------------------------------------------------------------------------------------ */

static const uint8_t zigzag[16] = { 0, 1, 4, 8, 5, 2, 3, 6, 9, 12, 13, 10, 7, 11, 14, 15 };
static const uint8_t qpc_hi[22] = {   /* Table 8-13, QPc for qPI 30..51 */
    29,30,31,32,32,33,34,34,35,35,36,36,37,37,37,38,38,38,39,39,39,39,
};
static const uint8_t alpha_tab[52] = {   /* Table 8-14 */
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,4,4,5,6,7,8,9,10,12,13,
    15,17,20,22,25,28,32,36,40,45,50,56,63,71,80,90,101,113,127,144,162,182,203,226,255,255,
};
static const uint8_t beta_tab[52] = {
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,2,2,2,3,3,3,3,4,4,4,
    6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13,14,14,15,15,16,16,17,17,18,18,
};
static const uint8_t tc0_tab[3][52] = {   /* Table 8-15, bS 1..3 */
    {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,1,1,
     1,1,1,1,1,1,1,2,2,2,2,3,3,3,4,4,4,5,6,6,7,8,9,10,11,13},
    {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,1,1,1,1,
     1,1,1,1,1,2,2,2,2,3,3,3,4,4,5,5,6,7,8,8,10,11,12,13,15,17},
    {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,1,1,1,1,1,1,1,1,
     1,2,2,2,2,3,3,3,4,4,4,5,6,6,7,8,9,10,11,13,14,16,18,20,23,25},
};
/* LevelScale(m, i, j) (8.5.8): v[m][0] where i and j are both even, v[m][1] where both are odd,
   v[m][2] otherwise. */
static const uint8_t level_v[6][3] = {
    {10,16,13},{11,18,14},{13,20,16},{14,23,18},{16,25,20},{18,29,23},
};

/* luma4x4BlkIdx -> position in the macroblock (6.4.3), and back from 4x4 raster position */
static const uint8_t blk_x[16] = { 0,4,0,4,8,12,8,12,0,4,0,4,8,12,8,12 };
static const uint8_t blk_y[16] = { 0,0,4,4,0,0,4,4,8,8,12,12,8,8,12,12 };
static const uint8_t blk_at[4][4] = { {0,1,4,5}, {2,3,6,7}, {8,9,12,13}, {10,11,14,15} };

/* ---- types ------------------------------------------------------------------------------------- */

enum { MB_I4, MB_I16, MB_PCM, MB_P, MB_SKIP };
enum { SL_P = 0, SL_I = 2 };

typedef struct {
    int valid, profile, log2_frame_num, poc_type, log2_poc_lsb, delta_zero;
    int mbw, mbh, crop[4];   /* crop left, right, top, bottom in luma samples */
} sps_t;

typedef struct {
    int valid, sps, cabac, pic_order_present, nref, weighted, init_qp, cqp_off;
    int dbk_ctrl, constrained, redundant;
} pps_t;

typedef struct {
    int16_t slice;           /* slice number in the picture, -1: not decoded yet */
    uint8_t type, cbp;       /* cbp: luma bits 0-3, chroma (0..2) << 4 */
    uint8_t cpred;           /* intra_chroma_pred_mode (0 for non-intra) */
    uint8_t qp;              /* QPY as the deblocking filter sees it (0 for I_PCM) */
    uint8_t dcf;             /* coded_block_flag of the DC blocks: bit 0 luma, 1 Cb, 2 Cr */
    uint8_t cacf;            /* coded_block_flag of the chroma AC blocks: bits 0-3 Cb, 4-7 Cr */
    uint8_t dbk_idc;
    int8_t dbk_a, dbk_b, cqp_off;
} mbinfo;

typedef struct { uint8_t st, mps; } cctx;

struct h264_dec {
    sps_t sps[32];
    pps_t pps[256];
    uint8_t *rbsp;
    size_t rbsp_cap;

    int mbw, mbh, bw;               /* macroblocks, and 4x4 blocks per row */
    uint8_t *pic[3][3];             /* three pictures of Y, Cb, Cr */
    int cur, ref, out;              /* indices in pic, -1 if none */
    int crop[4];
    mbinfo *mb;
    int8_t *ipm, *refi;             /* per 4x4 block: Intra4x4PredMode, refIdxL0 (-1 intra) */
    int16_t *mv;                    /* per 4x4 block: mvL0 x, y */
    uint8_t *mvd, *nz;              /* per 4x4 block: |mvd| x, y; coded_block_flag of luma */

    int in_pic, mbs_done, pic_ref, slices;

    /* the slice */
    const pps_t *pp;
    int slice_type, qp, nref, cabac_idc, dbk_idc, dbk_a, dbk_b;
    int wp, wd[3];                  /* explicit weighted prediction: log2 denominators Y, C, C */
    int16_t wt[32][3], wo[32][3];   /* per refIdxL0: weight and offset of Y, Cb, Cr */
    int mbx, mby, mba, cur_intra, prev_dqp_nz;
    uint16_t done_mask;             /* 4x4 blocks of the macroblock whose motion is known */
    const uint8_t *bits;
    size_t nbits, pos;
    uint32_t range, offset;
    cctx ctx[277];

    /* the macroblock's coefficients, as parsed (levels, in scan order) */
    int16_t coef[16][16], ldc[16], cdc[2][4], cac[2][4][16];
};

static int clip3(int lo, int hi, int v) { return v < lo ? lo : v > hi ? hi : v; }
static uint8_t clip1(int v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }

/* ---- bits -------------------------------------------------------------------------------------- */

/* The RBSP is followed by RBSP_PAD zero bytes, so up to 25 bits are read with one 32-bit load; bits
   past the end read as 0, as the spec's more_rbsp_data reads them. */
#define RBSP_PAD 16

static unsigned getn(h264_dec *d, int n)
{
    if (n <= 0) return 0;
    if (n > 25) {
        unsigned hi = getn(d, n - 16);
        return hi << 16 | getn(d, 16);
    }
    size_t byte = d->pos >> 3;
    uint32_t w = 0;
    if (byte < d->nbits / 8 + RBSP_PAD - 4) {
        const uint8_t *b = d->bits + byte;
        w = (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3];
        w <<= d->pos & 7;
    }
    d->pos += (size_t)n;
    return w >> (32 - n);
}

static unsigned get1(h264_dec *d) { return getn(d, 1); }

static unsigned ue(h264_dec *d)
{
    int z = 0;
    while (!get1(d)) {
        if (++z > 31) return 0;
    }
    return (1u << z) - 1 + getn(d, z);
}

static int se(h264_dec *d)
{
    unsigned k = ue(d);
    return (k & 1) ? (int)((k + 1) / 2) : -(int)(k / 2);
}

/* ---- parameter sets (7.3.2.1, 7.3.2.2) ----------------------------------------------------------- */

static int parse_sps(h264_dec *d)
{
    sps_t s;
    memset(&s, 0, sizeof s);
    s.profile = (int)getn(d, 8);
    getn(d, 16);   /* constraint flags, level_idc */
    unsigned id = ue(d);
    if (id > 31) return -1;
    if (s.profile >= 100) {
        LOGW(SUB_FILES, "h264: profile %d is not supported", s.profile);
        return -1;
    }
    s.log2_frame_num = (int)ue(d) + 4;
    s.poc_type = (int)ue(d);
    if (s.poc_type == 0) {
        s.log2_poc_lsb = (int)ue(d) + 4;
    } else if (s.poc_type == 1) {
        s.delta_zero = (int)get1(d);
        se(d);
        se(d);
        unsigned n = ue(d);
        for (unsigned i = 0; i < n && i < 256; i++) se(d);
    }
    ue(d);        /* num_ref_frames */
    get1(d);      /* gaps_in_frame_num_value_allowed_flag */
    s.mbw = (int)ue(d) + 1;
    s.mbh = (int)ue(d) + 1;
    if (!get1(d)) {
        LOGW(SUB_FILES, "h264: field pictures are not supported");
        return -1;
    }
    get1(d);      /* direct_8x8_inference_flag */
    if (get1(d)) {
        for (int i = 0; i < 4; i++) s.crop[i] = 2 * (int)ue(d);
    }
    if (s.mbw > 128 || s.mbh > 128) return -1;
    s.valid = 1;
    d->sps[id] = s;
    return 0;
}

static int parse_pps(h264_dec *d)
{
    pps_t p;
    memset(&p, 0, sizeof p);
    unsigned id = ue(d);
    p.sps = (int)ue(d);
    if (id > 255 || p.sps > 31) return -1;
    p.cabac = (int)get1(d);
    p.pic_order_present = (int)get1(d);
    if (ue(d) != 0) {
        LOGW(SUB_FILES, "h264: slice groups are not supported");
        return -1;
    }
    p.nref = (int)ue(d) + 1;
    ue(d);        /* num_ref_idx_l1_active_minus1 */
    p.weighted = (int)get1(d);
    getn(d, 2);   /* weighted_bipred_idc */
    p.init_qp = 26 + se(d);
    se(d);        /* pic_init_qs_minus26 */
    p.cqp_off = se(d);
    p.dbk_ctrl = (int)get1(d);
    p.constrained = (int)get1(d);
    p.redundant = (int)get1(d);
    p.valid = 1;
    d->pps[id] = p;
    return 0;
}

/* ---- pictures ---------------------------------------------------------------------------------- */

static void free_pics(h264_dec *d)
{
    for (int i = 0; i < 3; i++)
        for (int c = 0; c < 3; c++) { free(d->pic[i][c]); d->pic[i][c] = NULL; }
    free(d->mb); free(d->ipm); free(d->refi); free(d->mv); free(d->mvd); free(d->nz);
    d->mb = NULL; d->ipm = NULL; d->refi = NULL; d->mv = NULL; d->mvd = NULL; d->nz = NULL;
    d->mbw = d->mbh = 0;
}

static int alloc_pics(h264_dec *d, int mbw, int mbh)
{
    if (d->mbw == mbw && d->mbh == mbh) return 0;
    free_pics(d);
    size_t w = (size_t)mbw * 16, h = (size_t)mbh * 16, nb = (size_t)mbw * mbh * 16;
    for (int i = 0; i < 3; i++) {
        d->pic[i][0] = malloc(w * h);
        d->pic[i][1] = malloc(w * h / 4);
        d->pic[i][2] = malloc(w * h / 4);
        if (!d->pic[i][0] || !d->pic[i][1] || !d->pic[i][2]) goto fail;
        memset(d->pic[i][0], 0, w * h);
        memset(d->pic[i][1], 128, w * h / 4);
        memset(d->pic[i][2], 128, w * h / 4);
    }
    d->mb = calloc((size_t)mbw * mbh, sizeof *d->mb);
    d->ipm = calloc(nb, 1);
    d->refi = calloc(nb, 1);
    d->mv = calloc(nb * 2, sizeof *d->mv);
    d->mvd = calloc(nb * 2, 1);
    d->nz = calloc(nb, 1);
    if (!d->mb || !d->ipm || !d->refi || !d->mv || !d->mvd || !d->nz) goto fail;
    d->mbw = mbw;
    d->mbh = mbh;
    d->bw = mbw * 4;
    d->cur = 0;
    d->ref = d->out = -1;
    return 0;
fail:
    free_pics(d);
    return -1;
}

h264_dec *h264_create(void)
{
    h264_dec *d = calloc(1, sizeof *d);
    if (d) { d->cur = 0; d->ref = d->out = -1; }
    return d;
}

void h264_destroy(h264_dec *d)
{
    if (!d) return;
    free_pics(d);
    free(d->rbsp);
    free(d);
}

/* ---- CABAC (9.3.1.2, 9.3.3.2) ------------------------------------------------------------------- */

static void cabac_init(h264_dec *d)
{
    int col = d->slice_type == SL_I ? 0 : 1 + d->cabac_idc;
    int qp = clip3(0, 51, d->qp);
    for (int i = 0; i < 277; i++) {
        int pre = clip3(1, 126, ((cabac_mn[col][i][0] * qp) >> 4) + cabac_mn[col][i][1]);
        if (pre <= 63) { d->ctx[i].st = (uint8_t)(63 - pre); d->ctx[i].mps = 0; }
        else           { d->ctx[i].st = (uint8_t)(pre - 64); d->ctx[i].mps = 1; }
    }
}

static void engine_init(h264_dec *d)
{
    d->range = 510;
    d->offset = getn(d, 9);
}

static int bin(h264_dec *d, int ci)
{
    cctx *c = &d->ctx[ci];
    uint32_t lps = range_lps[c->st][(d->range >> 6) & 3];
    int v;
    d->range -= lps;
    if (d->offset >= d->range) {
        v = !c->mps;
        d->offset -= d->range;
        d->range = lps;
        if (c->st == 0) c->mps = (uint8_t)(1 - c->mps);
        c->st = trans_lps[c->st];
    } else {
        v = c->mps;
        if (c->st < 62) c->st++;
    }
    if (d->range < 256) {   /* renormalise: as many bits as the range is short of 9 */
        int k = 0;
        while ((d->range << k) < 256) k++;
        d->range <<= k;
        d->offset = (d->offset << k) | getn(d, k);
    }
    return v;
}

static int bypass(h264_dec *d)
{
    d->offset = (d->offset << 1) | get1(d);
    if (d->offset >= d->range) { d->offset -= d->range; return 1; }
    return 0;
}

static int terminate(h264_dec *d)
{
    d->range -= 2;
    if (d->offset >= d->range) return 1;   /* no renormalisation: the stream continues byte-aligned */
    if (d->range < 256) {   /* range was at least 256, so one bit */
        d->range <<= 1;
        d->offset = (d->offset << 1) | get1(d);
    }
    return 0;
}

/* ---- neighbours (6.4.8 to 6.4.11, frames only) -------------------------------------------------- */

static int mb_avail(const h264_dec *d, int mx, int my)
{
    if (mx < 0 || my < 0 || mx >= d->mbw || my >= d->mbh) return -1;
    int a = my * d->mbw + mx;
    return d->mb[a].slice == d->slices ? a : -1;
}

/* The 4x4 block covering luma sample (x, y) relative to the current macroblock, as an index into
   the per-block arrays, or -1 if its macroblock is not available. x may be -1..16, y -1..15; a
   sample right of the macroblock and below its top row is never available. */
static int nb4(const h264_dec *d, int x, int y, int *mbn)
{
    int mx = d->mbx, my = d->mby;
    if (y < 0) { my--; y += 16; }
    else if (x > 15) return -1;
    if (x < 0) { mx--; x += 16; }
    else if (x > 15) { mx++; x -= 16; }
    int a = mb_avail(d, mx, my);
    if (a < 0) return -1;
    if (mbn) *mbn = a;
    return (my * 4 + (y >> 2)) * d->bw + mx * 4 + (x >> 2);
}

static int blk_index(const h264_dec *d, int x, int y)   /* a block of the current macroblock */
{
    return (d->mby * 4 + (y >> 2)) * d->bw + d->mbx * 4 + (x >> 2);
}

/* ---- syntax elements --------------------------------------------------------------------------- */

static int dec_mb_type_i(h264_dec *d, int in_p)
{
    int b0;
    if (!in_p) {
        int inc = 0, a = mb_avail(d, d->mbx - 1, d->mby), b = mb_avail(d, d->mbx, d->mby - 1);
        if (a >= 0 && d->mb[a].type != MB_I4) inc++;
        if (b >= 0 && d->mb[b].type != MB_I4) inc++;
        b0 = bin(d, 3 + inc);
    } else {
        b0 = bin(d, 17);
    }
    if (!b0) return 0;
    if (terminate(d)) return 25;
    int base = in_p ? 17 : 3;
    int luma = bin(d, base + (in_p ? 1 : 3));
    int chroma = bin(d, base + (in_p ? 2 : 4));
    if (chroma) chroma = 1 + bin(d, base + (in_p ? 2 : 5));
    int p0 = bin(d, base + (in_p ? 3 : 6));
    int p1 = bin(d, base + (in_p ? 3 : 7));
    return 1 + p0 * 2 + p1 + 4 * chroma + 12 * luma;
}

/* P mb_type: 0 16x16, 1 16x8, 2 8x16, 3 8x8, 5 + the I mb_type for intra */
static int dec_mb_type_p(h264_dec *d)
{
    if (bin(d, 14)) return 5 + dec_mb_type_i(d, 1);
    if (!bin(d, 15)) return bin(d, 16) ? 3 : 0;
    return bin(d, 17) ? 1 : 2;
}

static int dec_sub_type(h264_dec *d)
{
    if (bin(d, 21)) return 0;
    if (!bin(d, 22)) return 1;
    return bin(d, 23) ? 2 : 3;
}

static int dec_ref_idx(h264_dec *d, int x, int y)
{
    int inc = 0, g;
    g = nb4(d, x - 1, y, NULL);
    if (g >= 0 && d->refi[g] > 0) inc += 1;
    g = nb4(d, x, y - 1, NULL);
    if (g >= 0 && d->refi[g] > 0) inc += 2;
    int v = 0;
    if (bin(d, 54 + inc)) {
        v = 1;
        if (bin(d, 58)) {
            v = 2;
            while (v < 32 && bin(d, 59)) v++;
        }
    }
    return v;
}

static int dec_mvd(h264_dec *d, int x, int y, int comp)
{
    int sum = 0, g, base = comp ? 47 : 40;
    g = nb4(d, x - 1, y, NULL);
    if (g >= 0) sum += d->mvd[g * 2 + comp];
    g = nb4(d, x, y - 1, NULL);
    if (g >= 0) sum += d->mvd[g * 2 + comp];
    int inc = sum < 3 ? 0 : sum > 32 ? 2 : 1;
    if (!bin(d, base + inc)) return 0;
    int v = 1;
    while (v < 9 && bin(d, base + (v >= 4 ? 6 : v + 2))) v++;
    if (v >= 9) {   /* UEG3 suffix */
        int k = 3;
        while (bypass(d)) { v += 1 << k; if (++k > 24) break; }
        while (k-- > 0) v += bypass(d) << k;
    }
    return bypass(d) ? -v : v;
}

static int dec_qp_delta(h264_dec *d)
{
    if (!bin(d, 60 + d->prev_dqp_nz)) return 0;
    int k = 1;
    if (bin(d, 62)) {
        k = 2;
        while (k < 104 && bin(d, 63)) k++;
    }
    return (k & 1) ? (k + 1) / 2 : -(k / 2);
}

static int dec_cbp(h264_dec *d)
{
    int a = mb_avail(d, d->mbx - 1, d->mby), b = mb_avail(d, d->mbx, d->mby - 1);
    int cbp = 0;
    for (int b8 = 0; b8 < 4; b8++) {
        int ca, cb;
        if (b8 & 1) ca = !((cbp >> (b8 - 1)) & 1);
        else ca = a >= 0 && !((d->mb[a].cbp >> (b8 + 1)) & 1);
        if (b8 & 2) cb = !((cbp >> (b8 - 2)) & 1);
        else cb = b >= 0 && !((d->mb[b].cbp >> (b8 + 2)) & 1);
        if (bin(d, 73 + ca + 2 * cb)) cbp |= 1 << b8;
    }
    int ca = a >= 0 && (d->mb[a].cbp >> 4) != 0;
    int cb = b >= 0 && (d->mb[b].cbp >> 4) != 0;
    if (bin(d, 77 + ca + 2 * cb)) {
        ca = a >= 0 && (d->mb[a].cbp >> 4) == 2;
        cb = b >= 0 && (d->mb[b].cbp >> 4) == 2;
        cbp |= (1 + bin(d, 77 + ca + 2 * cb + 4)) << 4;
    }
    return cbp;
}

/* coded_block_flag's condTermFlagN for a neighbour found by macroblock (DC blocks) */
static int cbf_mb(const h264_dec *d, int n, int bit)
{
    if (n < 0) return d->cur_intra;
    if (d->mb[n].type == MB_PCM) return 1;
    return (d->mb[n].dcf >> bit) & 1;
}

static int cbf_luma(const h264_dec *d, int x, int y)
{
    int g = nb4(d, x, y, NULL);
    return g < 0 ? d->cur_intra : d->nz[g];
}

static int cbf_chroma(const h264_dec *d, int comp, int blk, int left)
{
    int bx = blk & 1, by = blk >> 1;
    const mbinfo *m = &d->mb[d->mba];
    if (left && bx) return (m->cacf >> (comp * 4 + blk - 1)) & 1;
    if (!left && by) return (m->cacf >> (comp * 4 + blk - 2)) & 1;
    int n = left ? mb_avail(d, d->mbx - 1, d->mby) : mb_avail(d, d->mbx, d->mby - 1);
    if (n < 0) return d->cur_intra;
    int nb = left ? by * 2 + 1 : 2 + bx;
    return (d->mb[n].cacf >> (comp * 4 + nb)) & 1;
}

/* residual_block_cabac (7.3.5.3.3) with ctxBlockCat cat; levels in scan order into out[0..max) */
static int residual(h264_dec *d, int cat, int inc, int16_t *out, int max)
{
    static const uint8_t cbf_off[5] = { 0, 4, 8, 12, 16 };
    static const uint8_t sig_off[5] = { 0, 15, 29, 44, 47 };
    static const uint8_t abs_off[5] = { 0, 10, 20, 30, 39 };
    if (!bin(d, 85 + cbf_off[cat] + inc)) return 0;
    int pos[16], n = 0, i;
    for (i = 0; i < max - 1; i++) {
        int c = cat == 3 ? (i < 2 ? i : 2) : i;
        if (bin(d, 105 + sig_off[cat] + c)) {
            pos[n++] = i;
            if (bin(d, 166 + sig_off[cat] + c)) break;
        }
    }
    if (i == max - 1) pos[n++] = max - 1;
    int gt1 = 0, eq1 = 0, base = 227 + abs_off[cat];
    for (int k = n - 1; k >= 0; k--) {
        int v = 0;
        if (bin(d, base + (gt1 ? 0 : (eq1 + 1 < 4 ? eq1 + 1 : 4)))) {
            int c1 = 5 + (gt1 < 4 ? gt1 : 4);
            v = 1;
            while (v < 14 && bin(d, base + c1)) v++;
            if (v >= 14) {   /* UEG0 suffix */
                int e = 0;
                while (bypass(d)) { v += 1 << e; if (++e > 24) break; }
                while (e-- > 0) v += bypass(d) << e;
            }
        }
        int lev = v + 1;
        if (lev == 1) eq1++; else gt1++;
        out[pos[k]] = (int16_t)(bypass(d) ? -lev : lev);
    }
    return 1;
}

/* ---- motion vectors (8.4.1) --------------------------------------------------------------------- */

typedef struct { int avail, ref, x, y; } nbmv;

static void get_nb(const h264_dec *d, int x, int y, nbmv *o)
{
    int g = nb4(d, x, y, NULL);
    if (g >= 0 && x >= 0 && x < 16 && y >= 0 && !((d->done_mask >> ((y >> 2) * 4 + (x >> 2))) & 1))
        g = -1;   /* in this macroblock but not decoded yet */
    if (g < 0) { o->avail = 0; o->ref = -1; o->x = o->y = 0; return; }
    o->avail = 1;
    o->ref = d->refi[g];
    o->x = o->ref < 0 ? 0 : d->mv[g * 2];
    o->y = o->ref < 0 ? 0 : d->mv[g * 2 + 1];
}

static int median3(int a, int b, int c)
{
    int lo = a < b ? a : b, hi = a < b ? b : a;
    return c < lo ? lo : c > hi ? hi : c;
}

/* shape: 0 any, 1 16x8, 2 8x16; part: 0 or 1 */
static void mv_pred(const h264_dec *d, int x, int y, int w, int ref, int shape, int part,
                    int *mx, int *my)
{
    nbmv a, b, c;
    get_nb(d, x - 1, y, &a);
    get_nb(d, x, y - 1, &b);
    get_nb(d, x + w, y - 1, &c);
    if (!c.avail) get_nb(d, x - 1, y - 1, &c);
    if (shape == 1) {
        const nbmv *n = part == 0 ? &b : &a;
        if (n->ref == ref) { *mx = n->x; *my = n->y; return; }
    } else if (shape == 2) {
        const nbmv *n = part == 0 ? &a : &c;
        if (n->ref == ref) { *mx = n->x; *my = n->y; return; }
    }
    if (!b.avail && !c.avail && a.avail) { b = a; c = a; }
    int ma = a.ref == ref, mb = b.ref == ref, mc = c.ref == ref;
    if (ma + mb + mc == 1) {
        const nbmv *n = ma ? &a : mb ? &b : &c;
        *mx = n->x;
        *my = n->y;
        return;
    }
    *mx = median3(a.x, b.x, c.x);
    *my = median3(a.y, b.y, c.y);
}

static void set_motion(h264_dec *d, int x, int y, int w, int h, int ref, int mx, int my,
                       int dx, int dy)
{
    for (int j = y; j < y + h; j += 4) {
        for (int i = x; i < x + w; i += 4) {
            int g = blk_index(d, i, j);
            d->refi[g] = (int8_t)ref;
            d->mv[g * 2] = (int16_t)mx;
            d->mv[g * 2 + 1] = (int16_t)my;
            dx = dx < 0 ? -dx : dx;
            dy = dy < 0 ? -dy : dy;
            d->mvd[g * 2] = (uint8_t)(dx > 127 ? 127 : dx);
            d->mvd[g * 2 + 1] = (uint8_t)(dy > 127 ? 127 : dy);
            d->done_mask |= (uint16_t)(1u << ((j >> 2) * 4 + (i >> 2)));
        }
    }
}

static void set_ref(h264_dec *d, int x, int y, int w, int h, int ref)
{
    for (int j = y; j < y + h; j += 4)
        for (int i = x; i < x + w; i += 4) d->refi[blk_index(d, i, j)] = (int8_t)ref;
}

/* ---- prediction and reconstruction ------------------------------------------------------------- */

static int tap6(int a, int b, int c, int d, int e, int f)
{
    return a - 5 * b + 20 * c + 20 * d - 5 * e + f;
}

/* 8.4.2.2.1: luma sample interpolation for a w x h block (up to 16 x 16) at (x, y) moved by
   (mvx, mvy) quarter samples; reference samples outside the picture repeat its edge. Each position
   is one sample or the rounded average of two (Table 8-12): full samples G, H (right) and M (below),
   half samples b and s (horizontal taps, s one row below b), h and m (vertical taps, m one column
   right of h) and j (both). Only the planes the position uses are computed. */
enum { MC_G, MC_H, MC_M, MC_B, MC_S, MC_HH, MC_MM, MC_J, MC_NONE };
static const uint8_t mc_ops[16][2] = {
    {MC_G, MC_NONE}, {MC_G, MC_B},  {MC_B, MC_NONE},  {MC_H, MC_B},
    {MC_G, MC_HH},   {MC_B, MC_HH}, {MC_B, MC_J},     {MC_B, MC_MM},
    {MC_HH, MC_NONE}, {MC_HH, MC_J}, {MC_J, MC_NONE}, {MC_J, MC_MM},
    {MC_M, MC_HH},   {MC_HH, MC_S}, {MC_J, MC_S},     {MC_MM, MC_S},
};

static void mc_luma(h264_dec *d, const uint8_t *ref, uint8_t *dst, int x, int y, int w, int h,
                    int mvx, int mvy)
{
    int pw = d->mbw * 16, ph = d->mbh * 16;
    int xi = x + (mvx >> 2), yi = y + (mvy >> 2), xf = mvx & 3, yf = mvy & 3;
    uint8_t win[21 * 21];
    const uint8_t *src;
    int ss;
    if (xi >= 2 && yi >= 2 && xi + w + 3 <= pw && yi + h + 3 <= ph) {   /* read in place */
        src = ref + (yi - 2) * pw + (xi - 2);
        ss = pw;
    } else {
        ss = w + 5;
        for (int r = 0; r < h + 5; r++) {
            const uint8_t *row = ref + clip3(0, ph - 1, yi - 2 + r) * pw;
            for (int c = 0; c < w + 5; c++) win[r * ss + c] = row[clip3(0, pw - 1, xi - 2 + c)];
        }
        src = win;
    }
    const uint8_t *o1 = NULL, *o2 = NULL, *pl[8];
    int st[8];
    int op1 = mc_ops[yf * 4 + xf][0], op2 = mc_ops[yf * 4 + xf][1];
    int used = 1 << op1 | (op2 != MC_NONE ? 1 << op2 : 0);
    uint8_t bc[17 * 16], hc[16 * 17], jc[16 * 16];
    int b1[21][16];
    pl[MC_G] = src + 2 * ss + 2; st[MC_G] = ss;
    pl[MC_H] = src + 2 * ss + 3; st[MC_H] = ss;
    pl[MC_M] = src + 3 * ss + 2; st[MC_M] = ss;
    pl[MC_B] = bc; st[MC_B] = 16;
    pl[MC_S] = bc + 16; st[MC_S] = 16;
    pl[MC_HH] = hc; st[MC_HH] = 17;
    pl[MC_MM] = hc + 1; st[MC_MM] = 17;
    pl[MC_J] = jc; st[MC_J] = 16;
    if (used & (1 << MC_J)) {   /* horizontal tap sums on all h + 5 rows, then vertical taps on them */
        for (int r = 0; r < h + 5; r++) {
            const uint8_t *p = src + r * ss;
            for (int i = 0; i < w; i++)
                b1[r][i] = p[i] - 5 * p[i + 1] + 20 * p[i + 2] + 20 * p[i + 3] - 5 * p[i + 4] + p[i + 5];
        }
        for (int j = 0; j < h; j++)
            for (int i = 0; i < w; i++)
                jc[j * 16 + i] = clip1((tap6(b1[j][i], b1[j + 1][i], b1[j + 2][i], b1[j + 3][i], b1[j + 4][i],
                                             b1[j + 5][i]) + 512) >> 10);
    }
    if (used & (1 << MC_B | 1 << MC_S)) {   /* b at rows 0..h-1, s at 1..h of bc (picture rows +2) */
        int r0 = used & (1 << MC_B) ? 0 : 1, r1 = used & (1 << MC_S) ? h : h - 1;
        for (int r = r0; r <= r1; r++) {
            if (used & (1 << MC_J)) {
                for (int i = 0; i < w; i++) bc[r * 16 + i] = clip1((b1[r + 2][i] + 16) >> 5);
                continue;
            }
            const uint8_t *p = src + (r + 2) * ss;
            for (int i = 0; i < w; i++)
                bc[r * 16 + i] = clip1((p[i] - 5 * p[i + 1] + 20 * p[i + 2] + 20 * p[i + 3] - 5 * p[i + 4] + p[i + 5] + 16) >> 5);
        }
    }
    if (used & (1 << MC_HH | 1 << MC_MM)) {   /* h at columns 0..w-1, m at 1..w of hc (picture columns +2) */
        int c0 = used & (1 << MC_HH) ? 0 : 1, c1 = used & (1 << MC_MM) ? w : w - 1;
        for (int j = 0; j < h; j++) {
            const uint8_t *p = src + j * ss + 2;
            for (int c = c0; c <= c1; c++)
                hc[j * 17 + c] = clip1((p[c] - 5 * p[ss + c] + 20 * p[2 * ss + c] + 20 * p[3 * ss + c] - 5 * p[4 * ss + c] +
                                        p[5 * ss + c] + 16) >> 5);
        }
    }
    o1 = pl[op1];
    if (op2 == MC_NONE) {
        for (int j = 0; j < h; j++) memcpy(dst + j * pw, o1 + j * st[op1], (size_t)w);
        return;
    }
    o2 = pl[op2];
    for (int j = 0; j < h; j++) {
        const uint8_t *a = o1 + j * st[op1], *c = o2 + j * st[op2];
        uint8_t *o = dst + j * pw;
        for (int i = 0; i < w; i++) o[i] = (uint8_t)((a[i] + c[i] + 1) >> 1);
    }
}

/* 8.4.2.2.2: chroma sample interpolation, eighth samples */
static void mc_chroma(h264_dec *d, const uint8_t *ref, uint8_t *dst, int x, int y, int w, int h,
                      int mvx, int mvy)
{
    int pw = d->mbw * 8, ph = d->mbh * 8;
    int xi = x + (mvx >> 3), yi = y + (mvy >> 3), xf = mvx & 7, yf = mvy & 7;
    int wa = (8 - xf) * (8 - yf), wb = xf * (8 - yf), wc = (8 - xf) * yf, wd = xf * yf;
    if (xi >= 0 && yi >= 0 && xi + w + 1 <= pw && yi + h + 1 <= ph) {   /* inside: no edge to repeat */
        for (int j = 0; j < h; j++) {
            const uint8_t *r0 = ref + (yi + j) * pw + xi, *r1 = r0 + pw;
            for (int i = 0; i < w; i++)
                dst[j * pw + i] = (uint8_t)((wa * r0[i] + wb * r0[i + 1] + wc * r1[i] + wd * r1[i + 1] + 32) >> 6);
        }
        return;
    }
    for (int j = 0; j < h; j++) {
        int y0 = clip3(0, ph - 1, yi + j), y1 = clip3(0, ph - 1, yi + j + 1);
        for (int i = 0; i < w; i++) {
            int x0 = clip3(0, pw - 1, xi + i), x1 = clip3(0, pw - 1, xi + i + 1);
            int A = ref[y0 * pw + x0], B = ref[y0 * pw + x1], C = ref[y1 * pw + x0], D = ref[y1 * pw + x1];
            dst[j * pw + i] = (uint8_t)((wa * A + wb * B + wc * C + wd * D + 32) >> 6);
        }
    }
}

/* 8.4.2.3.2: explicit weighted sample prediction of a w x h block */
static void weight(uint8_t *p, int stride, int w, int h, int logwd, int wt, int o)
{
    for (int j = 0; j < h; j++) {
        for (int i = 0; i < w; i++) {
            int v = p[j * stride + i] * wt;
            p[j * stride + i] = clip1((logwd >= 1 ? (v + (1 << (logwd - 1))) >> logwd : v) + o);
        }
    }
}

static void inter_pred(h264_dec *d)
{
    int r = d->ref >= 0 ? d->ref : d->cur;
    int pw = d->mbw * 16, cw = d->mbw * 8;
    int x0 = d->mbx * 16, y0 = d->mby * 16;
    int g0 = blk_index(d, 0, 0), whole = 1;
    for (int k = 1; k < 16 && whole; k++) {
        int gk = blk_index(d, (k & 3) * 4, (k >> 2) * 4);
        whole = d->mv[gk * 2] == d->mv[g0 * 2] && d->mv[gk * 2 + 1] == d->mv[g0 * 2 + 1] && d->refi[gk] == d->refi[g0];
    }
    if (whole) {   /* the same motion everywhere (P_Skip, 16x16): one block, the same samples */
        int mx = d->mv[g0 * 2], my = d->mv[g0 * 2 + 1], ri = d->refi[g0] & 31;
        uint8_t *dy = d->pic[d->cur][0] + y0 * pw + x0;
        mc_luma(d, d->pic[r][0], dy, x0, y0, 16, 16, mx, my);
        if (d->wp) weight(dy, pw, 16, 16, d->wd[0], d->wt[ri][0], d->wo[ri][0]);
        for (int c = 1; c < 3; c++) {
            uint8_t *dc = d->pic[d->cur][c] + (y0 / 2) * cw + x0 / 2;
            mc_chroma(d, d->pic[r][c], dc, x0 / 2, y0 / 2, 8, 8, mx, my);
            if (d->wp) weight(dc, cw, 8, 8, d->wd[c], d->wt[ri][c], d->wo[ri][c]);
        }
        return;
    }
    for (int q = 0; q < 4; q++) {
        int qx = (q & 1) * 8, qy = (q >> 1) * 8;
        int g = blk_index(d, qx, qy), same = 1;
        for (int k = 1; k < 4; k++) {
            int gk = blk_index(d, qx + (k & 1) * 4, qy + (k >> 1) * 4);
            if (d->mv[gk * 2] != d->mv[g * 2] || d->mv[gk * 2 + 1] != d->mv[g * 2 + 1] ||
                d->refi[gk] != d->refi[g]) same = 0;
        }
        int step = same ? 8 : 4;
        for (int by = qy; by < qy + 8; by += step) {
            for (int bx = qx; bx < qx + 8; bx += step) {
                int gb = blk_index(d, bx, by), mx = d->mv[gb * 2], my = d->mv[gb * 2 + 1];
                int px = x0 + bx, py = y0 + by;
                int ri = d->refi[gb] & 31;
                uint8_t *dy = d->pic[d->cur][0] + py * pw + px;
                mc_luma(d, d->pic[r][0], dy, px, py, step, step, mx, my);
                if (d->wp) weight(dy, pw, step, step, d->wd[0], d->wt[ri][0], d->wo[ri][0]);
                for (int c = 1; c < 3; c++) {
                    uint8_t *dc = d->pic[d->cur][c] + (py / 2) * cw + px / 2;
                    mc_chroma(d, d->pic[r][c], dc, px / 2, py / 2, step / 2, step / 2, mx, my);
                    if (d->wp) weight(dc, cw, step / 2, step / 2, d->wd[c], d->wt[ri][c], d->wo[ri][c]);
                }
            }
        }
    }
}

/* 8.5.10: the 4x4 inverse transform of c (raster order, already scaled), added to dst */
static void idct4_add(uint8_t *dst, int stride, int32_t *c)
{
    int32_t t[16];
    for (int i = 0; i < 4; i++) {   /* rows */
        int32_t *r = c + i * 4;
        int32_t e = r[0] + r[2], f = r[0] - r[2], g = (r[1] >> 1) - r[3], h = r[1] + (r[3] >> 1);
        t[i * 4 + 0] = e + h; t[i * 4 + 1] = f + g; t[i * 4 + 2] = f - g; t[i * 4 + 3] = e - h;
    }
    for (int i = 0; i < 4; i++) {   /* columns */
        int32_t e = t[i] + t[8 + i], f = t[i] - t[8 + i];
        int32_t g = (t[4 + i] >> 1) - t[12 + i], h = t[4 + i] + (t[12 + i] >> 1);
        int32_t o[4] = { e + h, f + g, f - g, e - h };
        for (int j = 0; j < 4; j++) dst[j * stride + i] = clip1(dst[j * stride + i] + ((o[j] + 32) >> 6));
    }
}

/* LevelScale(qP % 6, i, j) by raster position (level_v spread over the 4x4 block) */
static const uint8_t level_pos[6][16] = {
    {10,13,10,13,13,16,13,16,10,13,10,13,13,16,13,16},
    {11,14,11,14,14,18,14,18,11,14,11,14,14,18,14,18},
    {13,16,13,16,16,20,16,20,13,16,13,16,16,20,16,20},
    {14,18,14,18,18,23,18,23,14,18,14,18,18,23,18,23},
    {16,20,16,20,20,25,20,25,16,20,16,20,20,25,20,25},
    {18,23,18,23,23,29,23,29,18,23,18,23,23,29,23,29},
};

/* one 4x4 block: levels in scan order (first = 0 for a full block, 1 for AC only), DC already
   scaled when first is 1 */
static void block_add(uint8_t *dst, int stride, const int16_t *lev, int first, int dc, int qp)
{
    int32_t c[16];
    int any = dc != 0, sh = qp / 6;
    const uint8_t *ls = level_pos[qp % 6];
    memset(c, 0, sizeof c);
    c[0] = dc;
    for (int k = first; k < 16; k++) {
        int l = lev[k - first];
        if (!l) continue;
        int pos = zigzag[k];
        c[pos] = (l * ls[pos]) << sh;
        any = 1;
    }
    if (any) idct4_add(dst, stride, c);
}

static int chroma_qp(int qp, int off)
{
    int q = clip3(0, 51, qp + off);
    return q < 30 ? q : qpc_hi[q - 30];
}

/* Intra_4x4 prediction (8.3.1.2) of the block at (x, y) of the macroblock */
static void intra4(h264_dec *d, int blk, int mode)
{
    int pw = d->mbw * 16, x = blk_x[blk], y = blk_y[blk];
    uint8_t *p = d->pic[d->cur][0] + (d->mby * 16 + y) * pw + d->mbx * 16 + x;
    int al = nb4(d, x - 1, y, NULL) >= 0, at = nb4(d, x, y - 1, NULL) >= 0;
    int atl = nb4(d, x - 1, y - 1, NULL) >= 0, atr = nb4(d, x + 4, y - 1, NULL) >= 0;
    if (atr && y > 0 && x + 4 < 16 && blk_at[(y - 1) >> 2][(x + 4) >> 2] > blk) atr = 0;
    int T[9], L[5];   /* T[0] and L[0] are p[-1,-1]; T[1..8] p[0..7,-1]; L[1..4] p[-1,0..3] */
    T[0] = L[0] = atl ? p[-pw - 1] : 128;
    for (int i = 0; i < 4; i++) T[1 + i] = at ? p[-pw + i] : 128;
    for (int i = 4; i < 8; i++) T[1 + i] = atr ? p[-pw + i] : T[4];
    for (int i = 0; i < 4; i++) L[1 + i] = al ? p[i * pw - 1] : 128;
#define PT(i) T[(i) + 1]
#define PL(i) L[(i) + 1]
    for (int j = 0; j < 4; j++) {
        for (int i = 0; i < 4; i++) {
            int v;
            switch (mode) {
            case 0: v = PT(i); break;
            case 1: v = PL(j); break;
            case 2:
                if (al && at) v = (PT(0) + PT(1) + PT(2) + PT(3) + PL(0) + PL(1) + PL(2) + PL(3) + 4) >> 3;
                else if (al) v = (PL(0) + PL(1) + PL(2) + PL(3) + 2) >> 2;
                else if (at) v = (PT(0) + PT(1) + PT(2) + PT(3) + 2) >> 2;
                else v = 128;
                break;
            case 3:
                if (i == 3 && j == 3) v = (PT(6) + 3 * PT(7) + 2) >> 2;
                else v = (PT(i + j) + 2 * PT(i + j + 1) + PT(i + j + 2) + 2) >> 2;
                break;
            case 4:
                if (i > j) v = (PT(i - j - 2) + 2 * PT(i - j - 1) + PT(i - j) + 2) >> 2;
                else if (i < j) v = (PL(j - i - 2) + 2 * PL(j - i - 1) + PL(j - i) + 2) >> 2;
                else v = (PT(0) + 2 * PT(-1) + PL(0) + 2) >> 2;
                break;
            case 5: {
                int z = 2 * i - j;
                if (z >= 0 && !(z & 1)) v = (PT(i - (j >> 1) - 1) + PT(i - (j >> 1)) + 1) >> 1;
                else if (z >= 0) v = (PT(i - (j >> 1) - 2) + 2 * PT(i - (j >> 1) - 1) + PT(i - (j >> 1)) + 2) >> 2;
                else if (z == -1) v = (PL(0) + 2 * PL(-1) + PT(0) + 2) >> 2;
                else v = (PL(j - 1) + 2 * PL(j - 2) + PL(j - 3) + 2) >> 2;
                break;
            }
            case 6: {
                int z = 2 * j - i;
                if (z >= 0 && !(z & 1)) v = (PL(j - (i >> 1) - 1) + PL(j - (i >> 1)) + 1) >> 1;
                else if (z >= 0) v = (PL(j - (i >> 1) - 2) + 2 * PL(j - (i >> 1) - 1) + PL(j - (i >> 1)) + 2) >> 2;
                else if (z == -1) v = (PL(0) + 2 * PL(-1) + PT(0) + 2) >> 2;
                else v = (PT(i - 1) + 2 * PT(i - 2) + PT(i - 3) + 2) >> 2;
                break;
            }
            case 7:
                if (!(j & 1)) v = (PT(i + (j >> 1)) + PT(i + (j >> 1) + 1) + 1) >> 1;
                else v = (PT(i + (j >> 1)) + 2 * PT(i + (j >> 1) + 1) + PT(i + (j >> 1) + 2) + 2) >> 2;
                break;
            default: {
                int z = i + 2 * j;
                if (z < 5 && !(z & 1)) v = (PL(j + (i >> 1)) + PL(j + (i >> 1) + 1) + 1) >> 1;
                else if (z < 5) v = (PL(j + (i >> 1)) + 2 * PL(j + (i >> 1) + 1) + PL(j + (i >> 1) + 2) + 2) >> 2;
                else if (z == 5) v = (PL(2) + 3 * PL(3) + 2) >> 2;
                else v = PL(3);
                break;
            }
            }
            p[j * pw + i] = (uint8_t)v;
        }
    }
#undef PT
#undef PL
}

/* Intra_16x16 (8.3.2) and chroma (8.3.3) prediction of an n x n block (n 16 or 8) */
static void intra_big(h264_dec *d, uint8_t *p, int pw, int n, int mode, int chroma)
{
    int al = mb_avail(d, d->mbx - 1, d->mby) >= 0, at = mb_avail(d, d->mbx, d->mby - 1) >= 0;
    if (!chroma) {   /* 16x16 modes 0 V, 1 H, 2 DC, 3 plane -> chroma order 0 DC, 1 H, 2 V, 3 plane */
        static const int map[4] = { 2, 1, 0, 3 };
        mode = map[mode & 3];
    }
    if (mode == 2) {
        for (int j = 0; j < n; j++) memcpy(p + j * pw, p - pw, (size_t)n);
    } else if (mode == 1) {
        for (int j = 0; j < n; j++) memset(p + j * pw, p[j * pw - 1], (size_t)n);
    } else if (mode == 3) {
        int h = 0, v = 0, half = n / 2;
        for (int k = 0; k < half; k++) {
            h += (k + 1) * (p[-pw + half + k] - p[-pw + half - 2 - k]);
            v += (k + 1) * (p[(half + k) * pw - 1] - p[(half - 2 - k) * pw - 1]);
        }
        int a = 16 * (p[(n - 1) * pw - 1] + p[-pw + n - 1]);
        int b = n == 16 ? (5 * h + 32) >> 6 : (34 * h + 32) >> 6;
        int c = n == 16 ? (5 * v + 32) >> 6 : (34 * v + 32) >> 6;
        for (int j = 0; j < n; j++)
            for (int i = 0; i < n; i++)
                p[j * pw + i] = clip1((a + b * (i - half + 1) + c * (j - half + 1) + 16) >> 5);
    } else if (n == 16) {   /* DC */
        int s = 0, v;
        for (int k = 0; k < 16; k++) s += (at ? p[-pw + k] : 0) + (al ? p[k * pw - 1] : 0);
        v = al && at ? (s + 16) >> 5 : (al || at) ? (s + 8) >> 4 : 128;
        for (int j = 0; j < 16; j++) memset(p + j * pw, v, 16);
    } else {   /* chroma DC, per 4x4 block (8.3.3.1) */
        for (int b = 0; b < 4; b++) {
            int xo = (b & 1) * 4, yo = (b >> 1) * 4, st = 0, sl = 0, v;
            uint8_t *q = p + yo * pw + xo;
            for (int k = 0; k < 4; k++) {
                if (at) st += p[-pw + xo + k];
                if (al) sl += p[(yo + k) * pw - 1];
            }
            if (xo == yo) v = al && at ? (st + sl + 4) >> 3 : at ? (st + 2) >> 2 : al ? (sl + 2) >> 2 : 128;
            else if (xo) v = at ? (st + 2) >> 2 : al ? (sl + 2) >> 2 : 128;
            else v = al ? (sl + 2) >> 2 : at ? (st + 2) >> 2 : 128;
            for (int j = 0; j < 4; j++) memset(q + j * pw, v, 4);
        }
    }
}

static void recon_chroma(h264_dec *d, int qp)
{
    const mbinfo *m = &d->mb[d->mba];
    int cw = d->mbw * 8;
    int qc = chroma_qp(qp, d->pp->cqp_off);
    for (int c = 0; c < 2; c++) {
        uint8_t *p = d->pic[d->cur][1 + c] + d->mby * 8 * cw + d->mbx * 8;
        int16_t *dc = d->cdc[c];
        int f[4] = { dc[0] + dc[1] + dc[2] + dc[3], dc[0] - dc[1] + dc[2] - dc[3],
                     dc[0] + dc[1] - dc[2] - dc[3], dc[0] - dc[1] - dc[2] + dc[3] };
        int ls = level_v[qc % 6][0];
        for (int b = 0; b < 4; b++) {
            int s = qc >= 6 ? (f[b] * ls) << (qc / 6 - 1) : (f[b] * ls) >> 1;   /* (8-258) */
            if (!(m->cbp >> 4)) s = 0;
            block_add(p + (b >> 1) * 4 * cw + (b & 1) * 4, cw, d->cac[c][b], 1, s, qc);
        }
    }
}

/* ---- macroblock layer -------------------------------------------------------------------------- */

static void clear_mb_blocks(h264_dec *d, int ipm)
{
    for (int y = 0; y < 16; y += 4) {
        for (int x = 0; x < 16; x += 4) {
            int g = blk_index(d, x, y);
            d->ipm[g] = (int8_t)ipm;
            d->refi[g] = -1;
            d->mv[g * 2] = d->mv[g * 2 + 1] = 0;
            d->mvd[g * 2] = d->mvd[g * 2 + 1] = 0;
            d->nz[g] = 0;
        }
    }
}

static int decode_mb(h264_dec *d)
{
    mbinfo *m = &d->mb[d->mba];
    m->slice = (int16_t)d->slices;
    m->dcf = m->cacf = 0;
    m->cbp = 0;
    m->cpred = 0;
    m->dbk_idc = (uint8_t)d->dbk_idc;
    m->dbk_a = (int8_t)d->dbk_a;
    m->dbk_b = (int8_t)d->dbk_b;
    m->cqp_off = (int8_t)d->pp->cqp_off;
    d->done_mask = 0;
    clear_mb_blocks(d, 2);
    int pw = d->mbw * 16, cw = d->mbw * 8;
    uint8_t *py = d->pic[d->cur][0] + d->mby * 16 * pw + d->mbx * 16;

    if (d->slice_type == SL_P) {
        int a = mb_avail(d, d->mbx - 1, d->mby), b = mb_avail(d, d->mbx, d->mby - 1);
        int inc = (a >= 0 && d->mb[a].type != MB_SKIP) + (b >= 0 && d->mb[b].type != MB_SKIP);
        if (bin(d, 11 + inc)) {   /* P_Skip (8.4.1.1) */
            m->type = MB_SKIP;
            m->qp = (uint8_t)d->qp;
            d->cur_intra = 0;
            nbmv na, nb;
            int mx = 0, my = 0;
            get_nb(d, -1, 0, &na);
            get_nb(d, 0, -1, &nb);
            if (na.avail && nb.avail && !(na.ref == 0 && !na.x && !na.y) && !(nb.ref == 0 && !nb.x && !nb.y))
                mv_pred(d, 0, 0, 16, 0, 0, 0, &mx, &my);
            set_motion(d, 0, 0, 16, 16, 0, mx, my, 0, 0);
            inter_pred(d);
            d->prev_dqp_nz = 0;
            return 0;
        }
    }

    int t = d->slice_type == SL_I ? dec_mb_type_i(d, 0) : dec_mb_type_p(d);
    int itype = -1;   /* I mb_type, or -1 for inter */
    if (d->slice_type == SL_I) itype = t;
    else if (t >= 5) itype = t - 5;
    d->cur_intra = itype >= 0;

    if (itype == 25) {   /* I_PCM (7.3.5): byte-aligned samples, then the engine restarts */
        m->type = MB_PCM;
        m->qp = 0;
        m->cbp = 0x2F;
        m->dcf = 7;
        m->cacf = 0xFF;
        d->pos = (d->pos + 7) & ~(size_t)7;
        for (int j = 0; j < 16; j++)
            for (int i = 0; i < 16; i++) py[j * pw + i] = (uint8_t)getn(d, 8);
        for (int c = 1; c < 3; c++) {
            uint8_t *pc = d->pic[d->cur][c] + d->mby * 8 * cw + d->mbx * 8;
            for (int j = 0; j < 8; j++)
                for (int i = 0; i < 8; i++) pc[j * cw + i] = (uint8_t)getn(d, 8);
        }
        for (int y = 0; y < 16; y += 4)
            for (int x = 0; x < 16; x += 4) d->nz[blk_index(d, x, y)] = 1;
        engine_init(d);
        d->prev_dqp_nz = 0;
        return 0;
    }

    int modes[16];
    if (itype == 0) {   /* I_NxN: Intra4x4PredMode (8.3.1.1) */
        m->type = MB_I4;
        for (int k = 0; k < 16; k++) {
            int x = blk_x[k], y = blk_y[k];
            int ga = nb4(d, x - 1, y, NULL), gb = nb4(d, x, y - 1, NULL), pred = 2;
            if (ga >= 0 && gb >= 0) pred = d->ipm[ga] < d->ipm[gb] ? d->ipm[ga] : d->ipm[gb];
            int mode = pred;
            if (!bin(d, 68)) {
                int rem = bin(d, 69);
                rem |= bin(d, 69) << 1;
                rem |= bin(d, 69) << 2;
                mode = rem < pred ? rem : rem + 1;
            }
            modes[k] = mode;
            d->ipm[blk_index(d, x, y)] = (int8_t)mode;
        }
    } else if (itype > 0) {
        m->type = MB_I16;
    } else {
        m->type = MB_P;
    }

    if (itype >= 0) {   /* intra_chroma_pred_mode */
        int a = mb_avail(d, d->mbx - 1, d->mby), b = mb_avail(d, d->mbx, d->mby - 1);
        int inc = (a >= 0 && d->mb[a].cpred != 0) + (b >= 0 && d->mb[b].cpred != 0);
        int v = 0;
        if (bin(d, 64 + inc)) {
            v = 1;
            if (bin(d, 67)) v = bin(d, 67) ? 3 : 2;
        }
        m->cpred = (uint8_t)v;
    } else {   /* inter prediction: mb_pred / sub_mb_pred */
        int nref = d->nref;
        if (t == 3) {
            int sub[4], ref[4];
            for (int k = 0; k < 4; k++) sub[k] = dec_sub_type(d);
            for (int k = 0; k < 4; k++) {
                ref[k] = nref > 1 ? dec_ref_idx(d, (k & 1) * 8, (k >> 1) * 8) : 0;
                set_ref(d, (k & 1) * 8, (k >> 1) * 8, 8, 8, ref[k]);
            }
            for (int k = 0; k < 4; k++) {
                static const int sw[4] = { 8, 8, 4, 4 }, sh[4] = { 8, 4, 8, 4 };
                int w = sw[sub[k]], h = sh[sub[k]];
                for (int sy = 0; sy < 8; sy += h) {
                    for (int sx = 0; sx < 8; sx += w) {
                        int x = (k & 1) * 8 + sx, y = (k >> 1) * 8 + sy, mx, my;
                        int dx = dec_mvd(d, x, y, 0), dy = dec_mvd(d, x, y, 1);
                        mv_pred(d, x, y, w, ref[k], 0, 0, &mx, &my);
                        set_motion(d, x, y, w, h, ref[k], mx + dx, my + dy, dx, dy);
                    }
                }
            }
        } else {
            int np = t == 0 ? 1 : 2, ref[2] = { 0, 0 };
            int pwid = t == 2 ? 8 : 16, phgt = t == 1 ? 8 : 16;
            for (int k = 0; k < np; k++) {
                int x = t == 2 ? k * 8 : 0, y = t == 1 ? k * 8 : 0;
                ref[k] = nref > 1 ? dec_ref_idx(d, x, y) : 0;
                set_ref(d, x, y, pwid, phgt, ref[k]);
            }
            for (int k = 0; k < np; k++) {
                int x = t == 2 ? k * 8 : 0, y = t == 1 ? k * 8 : 0, mx, my;
                int dx = dec_mvd(d, x, y, 0), dy = dec_mvd(d, x, y, 1);
                mv_pred(d, x, y, pwid, ref[k], t, k, &mx, &my);
                set_motion(d, x, y, pwid, phgt, ref[k], mx + dx, my + dy, dx, dy);
            }
        }
    }

    int cbp;
    if (itype > 0) cbp = ((itype - 1) >= 12 ? 15 : 0) | ((((itype - 1) >> 2) % 3) << 4);
    else cbp = dec_cbp(d);
    m->cbp = (uint8_t)cbp;

    int dqp = 0;
    if (cbp || itype > 0) dqp = dec_qp_delta(d);
    d->prev_dqp_nz = dqp != 0;
    d->qp = (d->qp + dqp + 52) % 52;
    m->qp = (uint8_t)d->qp;

    /* residual (7.3.5.3) */
    memset(d->coef, 0, sizeof d->coef);
    memset(d->ldc, 0, sizeof d->ldc);
    memset(d->cdc, 0, sizeof d->cdc);
    memset(d->cac, 0, sizeof d->cac);
    if (itype > 0) {
        int a = mb_avail(d, d->mbx - 1, d->mby), b = mb_avail(d, d->mbx, d->mby - 1);
        if (residual(d, 0, cbf_mb(d, a, 0) + 2 * cbf_mb(d, b, 0), d->ldc, 16)) m->dcf |= 1;
    }
    for (int k = 0; k < 16; k++) {
        if (!((cbp >> (k >> 2)) & 1)) continue;
        int x = blk_x[k], y = blk_y[k];
        int inc = cbf_luma(d, x - 1, y) + 2 * cbf_luma(d, x, y - 1);
        int coded = itype > 0 ? residual(d, 1, inc, d->coef[k], 15) : residual(d, 2, inc, d->coef[k], 16);
        d->nz[blk_index(d, x, y)] = (uint8_t)coded;
    }
    if (cbp >> 4) {
        for (int c = 0; c < 2; c++) {
            int a = mb_avail(d, d->mbx - 1, d->mby), b = mb_avail(d, d->mbx, d->mby - 1);
            if (residual(d, 3, cbf_mb(d, a, 1 + c) + 2 * cbf_mb(d, b, 1 + c), d->cdc[c], 4))
                m->dcf |= (uint8_t)(2 << c);
        }
        if ((cbp >> 4) == 2) {
            for (int c = 0; c < 2; c++) {
                for (int b = 0; b < 4; b++) {
                    int inc = cbf_chroma(d, c, b, 1) + 2 * cbf_chroma(d, c, b, 0);
                    if (residual(d, 4, inc, d->cac[c][b], 15)) m->cacf |= (uint8_t)(1 << (c * 4 + b));
                }
            }
        }
    }

    /* reconstruction */
    int qp = d->qp;
    if (itype == 0) {
        for (int k = 0; k < 16; k++) {
            intra4(d, k, modes[k]);
            block_add(py + blk_y[k] * pw + blk_x[k], pw, d->coef[k], 0, 0, qp);
        }
    } else if (itype > 0) {
        intra_big(d, py, pw, 16, (itype - 1) & 3, 0);
        int c[16], f[16];   /* inverse Hadamard of the DC levels (8.5.6) */
        for (int k = 0; k < 16; k++) c[zigzag[k]] = d->ldc[k];
        for (int j = 0; j < 4; j++) {
            int *r = c + j * 4;
            int s0 = r[0] + r[1], s1 = r[0] - r[1], s2 = r[2] + r[3], s3 = r[2] - r[3];
            r[0] = s0 + s2; r[1] = s0 - s2; r[2] = s1 - s3; r[3] = s1 + s3;
        }
        for (int i = 0; i < 4; i++) {
            int s0 = c[i] + c[4 + i], s1 = c[i] - c[4 + i], s2 = c[8 + i] + c[12 + i], s3 = c[8 + i] - c[12 + i];
            f[i] = s0 + s2; f[4 + i] = s0 - s2; f[8 + i] = s1 - s3; f[12 + i] = s1 + s3;
        }
        int ls = level_v[qp % 6][0];
        for (int k = 0; k < 16; k++) {
            int pos = (blk_y[k] / 4) * 4 + blk_x[k] / 4, dc;
            if (qp >= 12) dc = (f[pos] * ls) << (qp / 6 - 2);                       /* (8-255) */
            else dc = (f[pos] * ls + (1 << (1 - qp / 6))) >> (2 - qp / 6);           /* (8-256) */
            block_add(py + blk_y[k] * pw + blk_x[k], pw, d->coef[k], 1, dc, qp);
        }
    } else {
        inter_pred(d);
        for (int k = 0; k < 16; k++)
            if ((cbp >> (k >> 2)) & 1) block_add(py + blk_y[k] * pw + blk_x[k], pw, d->coef[k], 0, 0, qp);
    }
    if (itype >= 0) {
        for (int c = 1; c < 3; c++)
            intra_big(d, d->pic[d->cur][c] + d->mby * 8 * cw + d->mbx * 8, cw, 8, m->cpred, 1);
    }
    recon_chroma(d, qp);
    return 0;
}

/* ---- deblocking (8.7) -------------------------------------------------------------------------- */

static void filter_line(uint8_t *q, int st, int bs, int alpha, int beta, int tc0, int chroma)
{
    int p0 = q[-st], p1 = q[-2 * st], q0 = q[0], q1 = q[st];
    int dpq = p0 - q0;
    if ((dpq < 0 ? -dpq : dpq) >= alpha) return;
    if (abs(p1 - p0) >= beta || abs(q1 - q0) >= beta) return;
    if (chroma) {
        if (bs < 4) {
            int tc = tc0 + 1;
            int delta = clip3(-tc, tc, (((q0 - p0) << 2) + (p1 - q1) + 4) >> 3);
            q[-st] = clip1(p0 + delta);
            q[0] = clip1(q0 - delta);
        } else {
            q[-st] = (uint8_t)((2 * p1 + p0 + q1 + 2) >> 2);
            q[0] = (uint8_t)((2 * q1 + q0 + p1 + 2) >> 2);
        }
        return;
    }
    int p2 = q[-3 * st], q2 = q[2 * st];
    int ap = abs(p2 - p0) < beta, aq = abs(q2 - q0) < beta;
    if (bs < 4) {
        int tc = tc0 + ap + aq;
        int delta = clip3(-tc, tc, (((q0 - p0) << 2) + (p1 - q1) + 4) >> 3);
        if (ap) q[-2 * st] = (uint8_t)(p1 + clip3(-tc0, tc0, (p2 + ((p0 + q0 + 1) >> 1) - (p1 << 1)) >> 1));
        if (aq) q[st] = (uint8_t)(q1 + clip3(-tc0, tc0, (q2 + ((p0 + q0 + 1) >> 1) - (q1 << 1)) >> 1));
        q[-st] = clip1(p0 + delta);
        q[0] = clip1(q0 - delta);
    } else {
        int p3 = q[-4 * st], q3 = q[3 * st];
        int strong = abs(p0 - q0) < ((alpha >> 2) + 2);
        if (ap && strong) {
            q[-st] = (uint8_t)((p2 + 2 * p1 + 2 * p0 + 2 * q0 + q1 + 4) >> 3);
            q[-2 * st] = (uint8_t)((p2 + p1 + p0 + q0 + 2) >> 2);
            q[-3 * st] = (uint8_t)((2 * p3 + 3 * p2 + p1 + p0 + q0 + 4) >> 3);
        } else {
            q[-st] = (uint8_t)((2 * p1 + p0 + q1 + 2) >> 2);
        }
        if (aq && strong) {
            q[0] = (uint8_t)((p1 + 2 * p0 + 2 * q0 + 2 * q1 + q2 + 4) >> 3);
            q[st] = (uint8_t)((p0 + q0 + q1 + q2 + 2) >> 2);
            q[2 * st] = (uint8_t)((2 * q3 + 3 * q2 + q1 + q0 + p0 + 4) >> 3);
        } else {
            q[0] = (uint8_t)((2 * q1 + q0 + p1 + 2) >> 2);
        }
    }
}

static int is_intra(int type) { return type <= MB_PCM; }

/* bS (8.7.2.1) between 4x4 blocks gp (in macroblock mp) and gq (in mq) */
static int strength(const h264_dec *d, int mp, int mq, int gp, int gq, int mbedge)
{
    if (is_intra(d->mb[mp].type) || is_intra(d->mb[mq].type)) return mbedge ? 4 : 3;
    if (d->nz[gp] || d->nz[gq]) return 2;
    /* one reference picture: every refIdx names the same picture */
    if (abs(d->mv[gp * 2] - d->mv[gq * 2]) >= 4 || abs(d->mv[gp * 2 + 1] - d->mv[gq * 2 + 1]) >= 4) return 1;
    return 0;
}

static void deblock_mb(h264_dec *d, int mx, int my)
{
    int a = my * d->mbw + mx;
    const mbinfo *q = &d->mb[a];
    if (q->slice < 0 || q->dbk_idc == 1) return;
    int pw = d->mbw * 16, cw = d->mbw * 8;
    for (int dir = 0; dir < 2; dir++) {   /* 0: vertical edges, 1: horizontal edges */
        for (int e = 0; e < 4; e++) {
            int pa = a;
            if (e == 0) {
                if (dir == 0 ? mx == 0 : my == 0) continue;
                pa = dir == 0 ? a - 1 : a - d->mbw;
                if (q->dbk_idc == 2 && d->mb[pa].slice != q->slice) continue;
            }
            int bs[4], any = 0;
            for (int k = 0; k < 4; k++) {
                int bx = mx * 4 + (dir == 0 ? e : k), by = my * 4 + (dir == 0 ? k : e);
                int gq = by * d->bw + bx, gp = dir == 0 ? gq - 1 : gq - d->bw;
                bs[k] = strength(d, pa, a, gp, gq, e == 0);
                any |= bs[k];
            }
            if (!any) continue;
            const mbinfo *p = &d->mb[pa];
            /* luma */
            int qpav = (p->qp + q->qp + 1) >> 1;
            int ia = clip3(0, 51, qpav + q->dbk_a), ib = clip3(0, 51, qpav + q->dbk_b);
            int alpha = alpha_tab[ia], beta = beta_tab[ib];
            uint8_t *base = d->pic[d->cur][0] + my * 16 * pw + mx * 16;
            for (int k = 0; k < 16; k++) {
                int s = bs[k >> 2];
                if (!s) continue;
                uint8_t *ql = dir == 0 ? base + k * pw + e * 4 : base + e * 4 * pw + k;
                filter_line(ql, dir == 0 ? 1 : pw, s, alpha, beta, s < 4 ? tc0_tab[s - 1][ia] : 0, 0);
            }
            /* chroma: edges 0 and 2 of luma are chroma edges 0 and 1 */
            if (e & 1) continue;
            int qpc = (chroma_qp(p->qp, p->cqp_off) + chroma_qp(q->qp, q->cqp_off) + 1) >> 1;
            ia = clip3(0, 51, qpc + q->dbk_a);
            ib = clip3(0, 51, qpc + q->dbk_b);
            alpha = alpha_tab[ia];
            beta = beta_tab[ib];
            for (int c = 1; c < 3; c++) {
                uint8_t *cb = d->pic[d->cur][c] + my * 8 * cw + mx * 8;
                for (int k = 0; k < 8; k++) {
                    int s = bs[k >> 1];
                    if (!s) continue;
                    uint8_t *ql = dir == 0 ? cb + k * cw + e * 2 : cb + e * 2 * cw + k;
                    filter_line(ql, dir == 0 ? 1 : cw, s, alpha, beta, s < 4 ? tc0_tab[s - 1][ia] : 0, 1);
                }
            }
        }
    }
}

static int finish_picture(h264_dec *d)
{
    if (!d->in_pic) return 0;
    if (d->mbs_done < d->mbw * d->mbh)
        LOGW(SUB_FILES, "h264: picture ends after %d of %d macroblocks", d->mbs_done, d->mbw * d->mbh);
    for (int my = 0; my < d->mbh; my++)
        for (int mx = 0; mx < d->mbw; mx++) deblock_mb(d, mx, my);
    d->in_pic = 0;
    d->out = d->cur;
    if (d->pic_ref) d->ref = d->cur;
    for (int i = 0; i < 3; i++) {
        if (i != d->ref && i != d->out) { d->cur = i; break; }
    }
    return 1;
}

/* ---- slices (7.3.3, 7.3.4) ---------------------------------------------------------------------- */

static int decode_slice(h264_dec *d, int nal_type, int ref_idc, int *done)
{
    unsigned first = ue(d);
    unsigned st = ue(d) % 5;
    unsigned pid = ue(d);
    if (pid > 255 || !d->pps[pid].valid || !d->sps[d->pps[pid].sps].valid) return -1;
    const pps_t *pp = &d->pps[pid];
    const sps_t *s = &d->sps[pp->sps];
    if (st != SL_P && st != SL_I) {
        LOGW(SUB_FILES, "h264: slice type %u is not supported", st);
        return -1;
    }
    if (!pp->cabac) {
        LOGW(SUB_FILES, "h264: CAVLC streams are not supported");
        return -1;
    }
    if (alloc_pics(d, s->mbw, s->mbh)) return -1;
    if (first == 0 && d->in_pic) *done += finish_picture(d);
    if (!d->in_pic) {
        d->in_pic = 1;
        d->mbs_done = 0;
        d->slices = 0;
        d->pic_ref = ref_idc != 0;
        for (int i = 0; i < d->mbw * d->mbh; i++) d->mb[i].slice = -1;
        memcpy(d->crop, s->crop, sizeof d->crop);
    }
    d->slices++;
    getn(d, s->log2_frame_num);   /* frame_num */
    if (nal_type == 5) ue(d);      /* idr_pic_id */
    if (s->poc_type == 0) {
        getn(d, s->log2_poc_lsb);
        if (pp->pic_order_present) se(d);
    } else if (s->poc_type == 1 && !s->delta_zero) {
        se(d);
        if (pp->pic_order_present) se(d);
    }
    if (pp->redundant) ue(d);
    d->nref = pp->nref;
    if (st == SL_P) {
        if (get1(d)) d->nref = (int)ue(d) + 1;   /* num_ref_idx_active_override_flag */
        if (get1(d)) {                            /* ref_pic_list_reordering_flag_l0 */
            for (int k = 0; k < 64; k++) {
                unsigned idc = ue(d);
                if (idc == 3) break;
                ue(d);
            }
        }
    }
    d->wp = pp->weighted && st == SL_P;
    if (d->wp) {   /* pred_weight_table (7.3.3.2) */
        d->wd[0] = (int)ue(d) & 7;
        d->wd[1] = d->wd[2] = (int)ue(d) & 7;
        for (int i = 0; i < 32; i++) {
            for (int c = 0; c < 3; c++) { d->wt[i][c] = (int16_t)(1 << d->wd[c]); d->wo[i][c] = 0; }
        }
        for (int i = 0; i < d->nref && i < 32; i++) {
            if (get1(d)) { d->wt[i][0] = (int16_t)se(d); d->wo[i][0] = (int16_t)se(d); }
            if (get1(d)) {
                for (int c = 1; c < 3; c++) { d->wt[i][c] = (int16_t)se(d); d->wo[i][c] = (int16_t)se(d); }
            }
        }
    }
    if (ref_idc) {   /* dec_ref_pic_marking: one reference picture, so nothing to act on */
        if (nal_type == 5) {
            getn(d, 2);
        } else if (get1(d)) {
            for (int k = 0; k < 64; k++) {
                unsigned op = ue(d);
                if (op == 0) break;
                if (op == 1 || op == 3) ue(d);
                if (op == 2) ue(d);
                if (op == 3 || op == 6) ue(d);
                if (op == 4) ue(d);
            }
        }
    }
    d->cabac_idc = st == SL_I ? 0 : (int)ue(d);
    if (d->cabac_idc > 2) return -1;
    d->qp = pp->init_qp + se(d);
    d->dbk_idc = 0;
    d->dbk_a = d->dbk_b = 0;
    if (pp->dbk_ctrl) {
        d->dbk_idc = (int)ue(d);
        if (d->dbk_idc != 1) {
            d->dbk_a = 2 * se(d);
            d->dbk_b = 2 * se(d);
        }
    }
    d->slice_type = (int)st;
    d->pp = pp;

    /* slice_data: cabac_alignment_one_bit, then macroblocks */
    d->pos = (d->pos + 7) & ~(size_t)7;
    cabac_init(d);
    engine_init(d);
    d->prev_dqp_nz = 0;
    int total = d->mbw * d->mbh;
    d->mba = (int)first;
    for (;;) {
        if (d->mba >= total) return -1;
        d->mbx = d->mba % d->mbw;
        d->mby = d->mba / d->mbw;
        decode_mb(d);
        d->mbs_done++;
        if (d->pos > d->nbits + 64) return -1;   /* ran off the end of the slice */
        if (terminate(d)) break;
        d->mba++;
    }
    if (d->mbs_done >= total) *done += finish_picture(d);
    return 0;
}

/* ---- NAL units --------------------------------------------------------------------------------- */

static int nal_unit(h264_dec *d, const uint8_t *p, size_t n, int *done)
{
    if (n < 1) return 0;
    if (d->rbsp_cap < n + RBSP_PAD) {
        uint8_t *b = realloc(d->rbsp, n + RBSP_PAD);
        if (!b) return -1;
        d->rbsp = b;
        d->rbsp_cap = n + RBSP_PAD;
    }
    size_t o = 0;
    int zeros = 0;
    for (size_t i = 1; i < n; i++) {   /* emulation_prevention_three_byte (7.4.1) */
        if (zeros >= 2 && p[i] == 3) { zeros = 0; continue; }
        d->rbsp[o++] = p[i];
        zeros = p[i] == 0 ? zeros + 1 : 0;
    }
    memset(d->rbsp + o, 0, RBSP_PAD);
    d->bits = d->rbsp;
    d->nbits = o * 8;
    d->pos = 0;
    int type = p[0] & 31, ref_idc = (p[0] >> 5) & 3;
    switch (type) {
    case 1: case 5: return decode_slice(d, type, ref_idc, done);
    case 7: return parse_sps(d);
    case 8: return parse_pps(d);
    case 11: *done += finish_picture(d); return 0;   /* end of stream */
    default: return 0;                               /* AUD, SEI, ... */
    }
}

int h264_decode(h264_dec *d, const uint8_t *data, size_t n)
{
    int done = 0;
    size_t i = 0, start = SIZE_MAX;
    while (i + 2 < n) {
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
            if (start != SIZE_MAX) {
                size_t end = i;
                while (end > start && data[end - 1] == 0) end--;   /* trailing_zero_8bits */
                if (nal_unit(d, data + start, end - start, &done) < 0) return -1;
            }
            i += 3;
            start = i;
        } else {
            i++;
        }
    }
    if (start != SIZE_MAX && nal_unit(d, data + start, n - start, &done) < 0) return -1;
    return done;
}

/* ---- output ------------------------------------------------------------------------------------ */

int h264_picture_size(const h264_dec *d, int *w, int *h)
{
    if (d->out < 0) return 0;
    *w = d->mbw * 16 - d->crop[0] - d->crop[1];
    *h = d->mbh * 16 - d->crop[2] - d->crop[3];
    return 1;
}

const uint8_t *h264_plane(const h264_dec *d, int c, int *stride)
{
    if (d->out < 0 || c < 0 || c > 2) return NULL;
    int pw = d->mbw * 16 >> (c ? 1 : 0);
    *stride = pw;
    return d->pic[d->out][c] + (d->crop[2] >> (c ? 1 : 0)) * pw + (d->crop[0] >> (c ? 1 : 0));
}

void h264_to_rgba(const h264_dec *d, uint8_t *out, int out_stride)
{
    int w, h, ys, cs;
    if (!h264_picture_size(d, &w, &h)) return;
    const uint8_t *Y = h264_plane(d, 0, &ys), *U = h264_plane(d, 1, &cs), *V = h264_plane(d, 2, &cs);
    for (int j = 0; j < h; j++) {
        uint8_t *o = out + (size_t)j * out_stride;
        for (int i = 0; i < w; i++) {
            int c = 298 * (Y[j * ys + i] - 16) + 128;
            int u = U[(j >> 1) * cs + (i >> 1)] - 128, v = V[(j >> 1) * cs + (i >> 1)] - 128;
            o[i * 4 + 0] = clip1((c + 409 * v) >> 8);
            o[i * 4 + 1] = clip1((c - 100 * u - 208 * v) >> 8);
            o[i * 4 + 2] = clip1((c + 516 * u) >> 8);
            o[i * 4 + 3] = 255;
        }
    }
}
