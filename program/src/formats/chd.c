/* CHD v5 reading. The container (header, compressed map, CD track metadata, CD codecs) is SBPC's
   chd.c, extended here for the DVD type and the raw-data codecs; see chd.h. */
#include "formats/chd.h"

#include "core/log.h"
#include "formats/flac.h"
#include "formats/inflate.h"
#include "formats/lzma.h"
#include "formats/zstd.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CD_FRAME 2448
#define CD_SECTOR 2352
#define CD_SUBCODE 96
#define DATA 2048u

enum { CODEC_NONE, CODEC_ZLIB, CODEC_LZMA, CODEC_ZSTD, CODEC_FLAC, CODEC_HUFF,
       CODEC_CDZL, CODEC_CDLZ, CODEC_CDZS, CODEC_CDFL };

static const struct { char tag[5]; int codec; } codecs[] = {
    {"zlib", CODEC_ZLIB}, {"lzma", CODEC_LZMA}, {"zstd", CODEC_ZSTD}, {"flac", CODEC_FLAC}, {"huff", CODEC_HUFF},
    {"cdzl", CODEC_CDZL}, {"cdlz", CODEC_CDLZ}, {"cdzs", CODEC_CDZS}, {"cdfl", CODEC_CDFL},
};

/* map entry types (v5) */
enum {
    COMP_TYPE0 = 0, COMP_TYPE1, COMP_TYPE2, COMP_TYPE3, COMP_NONE, COMP_SELF, COMP_PARENT,
    COMP_RLE_SMALL, COMP_RLE_LARGE, COMP_SELF_0, COMP_SELF_1, COMP_PARENT_SELF, COMP_PARENT_0, COMP_PARENT_1
};

typedef struct {
    uint8_t type;
    uint32_t length;
    uint64_t offset;
    uint16_t crc;
} map_entry;

typedef struct {
    storage s;                     /* the 2048-byte-sector image */
    storage *file;
    int codec[4];
    char codec_tag[4][5];
    bool cd;                       /* unit = 2448-byte frames */
    uint32_t data_offset;          /* CD: where the 2048 user bytes start in a frame */
    uint32_t first_frame;          /* CD: the data track's first stored frame */
    uint64_t logical;
    uint32_t hunk_bytes, unit_bytes, hunks;
    map_entry *map;
    uint8_t *hunk, *cmp, *work;    /* cached hunk, compressed input, codec scratch */
    uint32_t cached;               /* hunk number in `hunk`, or ~0 */
} chd_image;

static uint32_t be16(const uint8_t *p) { return (uint32_t)p[0] << 8 | p[1]; }
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint64_t be48(const uint8_t *p) { return (uint64_t)be16(p) << 32 | be32(p + 2); }
static uint64_t be64(const uint8_t *p) { return (uint64_t)be32(p) << 32 | be32(p + 4); }

static bool read_at(chd_image *c, uint64_t off, void *buf, size_t n) { return storage_read(c->file, off, buf, n); }

static bool fail(char *err, size_t cap, const char *msg)
{
    if (err && cap) snprintf(err, cap, "%s", msg);
    return false;
}

/* ---- MSB-first bit reader and the small Huffman decoder of the map (16 codes, at most 8 bits) ---- */
typedef struct {
    const uint8_t *data;
    size_t len, off;
    uint32_t buf;
    int bits;
} bitin;

static uint32_t bi_peek(bitin *b, int n)
{
    if (n == 0) return 0;
    while (b->bits < n) {
        b->buf |= (uint32_t)(b->off < b->len ? b->data[b->off] : 0) << (24 - b->bits);
        b->off++;
        b->bits += 8;
    }
    return b->buf >> (32 - n);
}

static void bi_remove(bitin *b, int n) { b->buf <<= n; b->bits -= n; }

static uint32_t bi_read(bitin *b, int n)
{
    uint32_t v = 0;
    while (n > 16) {                 /* keep each step within the 32-bit window */
        v = (v << 16) | bi_read(b, 16);
        n -= 16;
    }
    v = (v << n) | bi_peek(b, n);
    bi_remove(b, n);
    return v;
}

#define HUFF_CODES 16
#define HUFF_BITS 8

typedef struct {
    uint8_t numbits[HUFF_CODES];
    uint16_t lookup[1 << HUFF_BITS];   /* symbol << 5 | length */
} huff;

static bool huff_import_rle(huff *h, bitin *b)
{
    uint32_t histo[33] = {0}, start = 0;
    uint32_t code[HUFF_CODES];
    int cur = 0;
    while (cur < HUFF_CODES) {
        int nb = (int)bi_read(b, 4);
        if (nb != 1) { h->numbits[cur++] = (uint8_t)nb; continue; }
        nb = (int)bi_read(b, 4);
        if (nb == 1) { h->numbits[cur++] = 1; continue; }
        {
            int rep = (int)bi_read(b, 4) + 3;
            while (rep-- && cur < HUFF_CODES) h->numbits[cur++] = (uint8_t)nb;
        }
    }
    /* canonical codes, longest lengths first */
    for (int i = 0; i < HUFF_CODES; i++) {
        if (h->numbits[i] > HUFF_BITS) return false;
        histo[h->numbits[i]]++;
    }
    for (int len = 32; len > 0; len--) {
        uint32_t next = (start + histo[len]) >> 1;
        if (len != 1 && next * 2 != start + histo[len]) return false;
        histo[len] = start;
        start = next;
    }
    for (int i = 0; i < HUFF_CODES; i++)
        code[i] = h->numbits[i] ? histo[h->numbits[i]]++ : 0;
    memset(h->lookup, 0, sizeof h->lookup);
    for (int i = 0; i < HUFF_CODES; i++) {
        int nb = h->numbits[i];
        if (!nb) continue;
        {
            int shift = HUFF_BITS - nb;
            uint32_t first = code[i] << shift, last = ((code[i] + 1) << shift) - 1;
            for (uint32_t k = first; k <= last && k < (1u << HUFF_BITS); k++) h->lookup[k] = (uint16_t)(i << 5 | nb);
        }
    }
    return true;
}

static int huff_decode(huff *h, bitin *b)
{
    uint16_t v = h->lookup[bi_peek(b, HUFF_BITS)];
    bi_remove(b, v & 0x1F);
    return v >> 5;
}

/* ---- map ---- */
static bool read_map(chd_image *c, uint64_t mapoff, char *err, size_t cap)
{
    uint8_t hdr[16];
    uint8_t *cmp;
    uint32_t mapbytes;
    uint64_t cur;
    int lenbits, selfbits, parentbits, rep = 0;
    uint8_t lastcomp = 0;
    uint32_t last_self = 0;
    uint64_t last_parent = 0;
    bitin b;
    huff h;

    c->map = calloc(c->hunks, sizeof *c->map);
    if (!c->map) return fail(err, cap, "out of memory");
    if (c->codec[0] == CODEC_NONE) {   /* uncompressed CHD: 4 bytes per hunk, offset in hunks */
        uint8_t e[4];
        for (uint32_t i = 0; i < c->hunks; i++) {
            if (!read_at(c, mapoff + (uint64_t)i * 4, e, 4)) return fail(err, cap, "cannot read the CHD map");
            c->map[i].type = COMP_NONE;
            c->map[i].offset = (uint64_t)be32(e) * c->hunk_bytes;
            c->map[i].length = c->hunk_bytes;
        }
        return true;
    }
    if (!read_at(c, mapoff, hdr, 16)) return fail(err, cap, "cannot read the CHD map");
    mapbytes = be32(hdr);
    cur = be48(hdr + 4);
    lenbits = hdr[12];
    selfbits = hdr[13];
    parentbits = hdr[14];
    if (mapbytes > c->file->size) return fail(err, cap, "damaged CHD map");
    cmp = malloc(mapbytes ? mapbytes : 1);
    if (!cmp || !read_at(c, mapoff + 16, cmp, mapbytes)) { free(cmp); return fail(err, cap, "cannot read the CHD map"); }
    memset(&b, 0, sizeof b);
    b.data = cmp;
    b.len = mapbytes;
    if (!huff_import_rle(&h, &b)) { free(cmp); return fail(err, cap, "damaged CHD map"); }
    /* compression type of every hunk, with run-length codes */
    for (uint32_t i = 0; i < c->hunks; i++) {
        if (rep > 0) { c->map[i].type = lastcomp; rep--; continue; }
        {
            int v = huff_decode(&h, &b);
            if (v == COMP_RLE_SMALL) { c->map[i].type = lastcomp; rep = 2 + huff_decode(&h, &b); }
            else if (v == COMP_RLE_LARGE) { c->map[i].type = lastcomp; rep = 2 + 16 + (huff_decode(&h, &b) << 4); rep += huff_decode(&h, &b); }
            else c->map[i].type = lastcomp = (uint8_t)v;
        }
    }
    /* then lengths, offsets and CRCs */
    for (uint32_t i = 0; i < c->hunks; i++) {
        map_entry *e = &c->map[i];
        uint64_t off = cur;
        uint32_t length = 0;
        uint16_t crc = 0;
        switch (e->type) {
        case COMP_TYPE0: case COMP_TYPE1: case COMP_TYPE2: case COMP_TYPE3:
            cur += length = bi_read(&b, lenbits);
            crc = (uint16_t)bi_read(&b, 16);
            break;
        case COMP_NONE:
            cur += length = c->hunk_bytes;
            crc = (uint16_t)bi_read(&b, 16);
            break;
        case COMP_SELF:
            last_self = (uint32_t)(off = bi_read(&b, selfbits));
            break;
        case COMP_PARENT:
            off = bi_read(&b, parentbits);
            last_parent = off;
            break;
        case COMP_SELF_1:
            last_self++;
            /* fall through */
        case COMP_SELF_0:
            e->type = COMP_SELF;
            off = last_self;
            break;
        case COMP_PARENT_SELF:
            e->type = COMP_PARENT;
            last_parent = off = (uint64_t)i * c->hunk_bytes / c->unit_bytes;
            break;
        case COMP_PARENT_1:
            last_parent += c->hunk_bytes / c->unit_bytes;
            /* fall through */
        case COMP_PARENT_0:
            e->type = COMP_PARENT;
            off = last_parent;
            break;
        default:
            free(cmp);
            return fail(err, cap, "damaged CHD map entry");
        }
        e->length = length;
        e->offset = off;
        e->crc = crc;
    }
    free(cmp);
    return true;
}

/* ---- CD track metadata: the first data track becomes the image ---- */
static bool read_cd_track(chd_image *c, uint64_t metaoff, char *err, size_t cap)
{
    uint32_t frame = 0;
    int guard = 0, tracks = 0;
    while (metaoff && guard++ < 1000) {
        uint8_t h[16];
        char text[256];
        uint32_t len;
        if (!read_at(c, metaoff, h, 16)) return fail(err, cap, "cannot read the CHD metadata");
        len = be32(h + 4) & 0xFFFFFF;
        if ((memcmp(h, "CHT2", 4) == 0 || memcmp(h, "CHTR", 4) == 0) && len < sizeof text) {
            int num = 0, frames = 0, pregap = 0;
            char type[32] = "", sub[32] = "", pgtype[32] = "";
            if (!read_at(c, metaoff + 16, text, len)) return fail(err, cap, "cannot read the CHD metadata");
            text[len] = 0;
            if (memcmp(h, "CHT2", 4) == 0)
                sscanf(text, "TRACK:%d TYPE:%31s SUBTYPE:%31s FRAMES:%d PREGAP:%d PGTYPE:%31s", &num, type, sub, &frames, &pregap, pgtype);
            else
                sscanf(text, "TRACK:%d TYPE:%31s SUBTYPE:%31s FRAMES:%d", &num, type, sub, &frames);
            tracks++;
            if (tracks == 1) {
                /* a stored pregap (PGTYPE V...) comes before the track's first sector */
                uint32_t skip = pgtype[0] == 'V' ? (uint32_t)pregap : 0;
                if (strcmp(type, "MODE1") == 0) c->data_offset = 0;
                else if (strcmp(type, "MODE1_RAW") == 0) c->data_offset = 16;
                else if (strcmp(type, "MODE2_RAW") == 0) c->data_offset = 24;   /* sync, header, subheader */
                else return fail(err, cap, "the CHD's first track is not a data track");
                if (frames <= (int)skip) return fail(err, cap, "damaged CHD track metadata");
                c->first_frame = frame + skip;
                c->s.size = (uint64_t)((uint32_t)frames - skip) * DATA;
            }
            frame += (uint32_t)((frames + 3) & ~3);   /* every track is padded to a multiple of 4 frames */
        }
        metaoff = be64(h + 8);
    }
    if (tracks == 0) return fail(err, cap, "a CD CHD without track metadata");
    return true;
}

static uint16_t crc16(const uint8_t *p, size_t n)
{
    uint16_t crc = 0xFFFF;
    while (n--) {
        crc ^= (uint16_t)(*p++ << 8);
        for (int i = 0; i < 8; i++) crc = (uint16_t)(crc & 0x8000 ? (crc << 1) ^ 0x1021 : crc << 1);
    }
    return crc;
}

/* ---- hunks ---- */
static bool decode_cd(chd_image *c, int codec, const uint8_t *src, uint32_t complen, uint8_t *dest)
{
    uint32_t frames = c->hunk_bytes / CD_FRAME;
    uint8_t *sec = c->work;
    if (codec == CODEC_CDFL) {
        if (rw_flac_decode(src, complen, sec, frames * CD_SECTOR / 4) < 0) return false;
    } else {
        /* the ECC bitmap, the sector stream's length, the sector stream, then the subcode stream
           (not needed: only user data is read) */
        uint32_t cbytes = c->hunk_bytes < 65536 ? 2 : 3, eccbytes = (frames + 7) / 8, hdr = eccbytes + cbytes;
        uint32_t base;
        if (complen < hdr) return false;
        base = cbytes == 2 ? be16(src + eccbytes) : (be16(src + eccbytes) << 8 | src[eccbytes + 2]);
        if (hdr + base > complen) return false;
        if (codec == CODEC_CDLZ) {
            if (rw_lzma_decode(src + hdr, base, sec, frames * CD_SECTOR, 3, 0, 2) < 0) return false;
        } else if (codec == CODEC_CDZS) {
            if (zstd_decompress(src + hdr, base, sec, frames * CD_SECTOR) != (long)(frames * CD_SECTOR)) return false;
        } else if (inflate_raw(src + hdr, base, sec, frames * CD_SECTOR) != (long)(frames * CD_SECTOR)) {
            return false;
        }
    }
    for (uint32_t i = 0; i < frames; i++) {
        memcpy(dest + i * CD_FRAME, sec + i * CD_SECTOR, CD_SECTOR);
        memset(dest + i * CD_FRAME + CD_SECTOR, 0, CD_SUBCODE);
    }
    return true;
}

static bool decode_raw(chd_image *c, int codec, const uint8_t *src, uint32_t complen, uint8_t *dest)
{
    uint32_t n = c->hunk_bytes;
    switch (codec) {
    case CODEC_ZLIB: return inflate_raw(src, complen, dest, n) == (long)n;
    case CODEC_LZMA: return rw_lzma_decode(src, complen, dest, n, 3, 0, 2) == 0;
    case CODEC_ZSTD: return zstd_decompress(src, complen, dest, n) == (long)n;
    case CODEC_FLAC:
        /* the data as 16-bit stereo samples; the first byte says which byte order they had */
        if (complen < 1 || (src[0] != 'L' && src[0] != 'B') || n % 4) return false;
        if (rw_flac_decode(src + 1, complen - 1, dest, n / 4) < 0) return false;
        if (src[0] == 'L')
            for (uint32_t i = 0; i < n; i += 2) { uint8_t t = dest[i]; dest[i] = dest[i + 1]; dest[i + 1] = t; }
        return true;
    default: return false;
    }
}

static bool read_hunk(chd_image *c, uint32_t hunk, uint8_t *dest, int depth)
{
    map_entry *e;
    if (hunk >= c->hunks || depth > 4) return false;
    e = &c->map[hunk];
    switch (e->type) {
    case COMP_TYPE0: case COMP_TYPE1: case COMP_TYPE2: case COMP_TYPE3: {
        int codec = c->codec[e->type];
        bool ok;
        if (codec == CODEC_HUFF) {
            LOGE(SUB_FILES, "chd: hunk %u uses the huff codec, which Red-Wings can't read yet", (unsigned)hunk);
            return false;
        }
        if (e->length > c->hunk_bytes * 2 || !read_at(c, e->offset, c->cmp, e->length)) return false;
        ok = c->cd ? decode_cd(c, codec, c->cmp, e->length, dest) : decode_raw(c, codec, c->cmp, e->length, dest);
        /* raw data hunks carry the CRC-16 of what they decode to (CD hunks' CRC includes the
           sync, ECC and subcode this reader doesn't rebuild) */
        if (ok && !c->cd && crc16(dest, c->hunk_bytes) != e->crc) {
            LOGE(SUB_FILES, "chd: hunk %u is damaged (CRC)", (unsigned)hunk);
            return false;
        }
        if (!ok) LOGE(SUB_FILES, "chd: hunk %u (%s) cannot be decoded", (unsigned)hunk, c->codec_tag[e->type]);
        return ok;
    }
    case COMP_NONE:
        if (e->offset == 0) { memset(dest, 0, c->hunk_bytes); return true; }
        if (!read_at(c, e->offset, dest, c->hunk_bytes)) return false;
        if (!c->cd && c->codec[0] != CODEC_NONE && crc16(dest, c->hunk_bytes) != e->crc) {
            LOGE(SUB_FILES, "chd: hunk %u is damaged (CRC)", (unsigned)hunk);
            return false;
        }
        return true;
    case COMP_SELF:
        return read_hunk(c, (uint32_t)e->offset, dest, depth + 1);
    default:
        return false;   /* parent CHDs are refused when opened */
    }
}

static bool cache_hunk(chd_image *c, uint32_t hunk)
{
    if (c->cached == hunk) return true;
    if (!read_hunk(c, hunk, c->hunk, 0)) { c->cached = ~0u; return false; }
    c->cached = hunk;
    return true;
}

static bool image_read(storage *s, uint64_t off, void *buf, size_t n)
{
    chd_image *c = (chd_image *)s;
    uint8_t *out = buf;
    while (n) {
        size_t take;
        if (c->cd) {
            uint64_t sector = off / DATA, frame = c->first_frame + sector;
            uint32_t per = c->hunk_bytes / CD_FRAME, in = (uint32_t)(off % DATA);
            if (frame / per > UINT32_MAX || !cache_hunk(c, (uint32_t)(frame / per))) return false;
            take = DATA - in < n ? DATA - in : n;
            memcpy(out, c->hunk + (frame % per) * CD_FRAME + c->data_offset + in, take);
        } else {
            uint64_t hunk = off / c->hunk_bytes;
            uint32_t in = (uint32_t)(off % c->hunk_bytes);
            if (hunk > UINT32_MAX || !cache_hunk(c, (uint32_t)hunk)) return false;
            take = c->hunk_bytes - in < n ? c->hunk_bytes - in : n;
            memcpy(out, c->hunk + in, take);
        }
        out += take;
        off += take;
        n -= take;
    }
    return true;
}

static void image_close(storage *s)
{
    chd_image *c = (chd_image *)s;
    free(c->map);
    free(c->hunk);
    free(c->cmp);
    free(c->work);
    free(c);
}

storage *chd_open_image(storage *file, char *err, size_t cap)
{
    uint8_t h[124];
    chd_image *c;
    if (!storage_read(file, 0, h, sizeof h) || memcmp(h, "MComprHD", 8) != 0) { fail(err, cap, "not a CHD file"); return NULL; }
    if (be32(h + 12) != 5) { fail(err, cap, "only CHD version 5 is supported (convert it again with a recent chdman)"); return NULL; }
    c = calloc(1, sizeof *c);
    if (!c) { fail(err, cap, "out of memory"); return NULL; }
    c->s.read = image_read;
    c->s.close = image_close;
    c->file = file;
    c->cached = ~0u;
    for (int i = 0; i < 4; i++) {
        const uint8_t *t = h + 16 + i * 4;
        c->codec[i] = -1;
        if ((t[0] | t[1] | t[2] | t[3]) == 0) c->codec[i] = CODEC_NONE;
        for (size_t k = 0; k < sizeof codecs / sizeof codecs[0]; k++)
            if (memcmp(t, codecs[k].tag, 4) == 0) c->codec[i] = codecs[k].codec;
        for (int k = 0; k < 4; k++) c->codec_tag[i][k] = (char)(t[k] >= 0x20 && t[k] < 0x7F ? t[k] : 0);
        if (c->codec[i] < 0) {
            if (err && cap) snprintf(err, cap, "this CHD uses the codec \"%s\", which Red-Wings can't read", c->codec_tag[i]);
            goto bad;
        }
    }
    {
        static const uint8_t zero[20] = {0};
        if (memcmp(h + 104, zero, 20) != 0) { fail(err, cap, "this CHD needs a parent CHD; only standalone CHDs are read"); goto bad; }
    }
    c->logical = be64(h + 32);
    c->hunk_bytes = be32(h + 56);
    c->unit_bytes = be32(h + 60);
    c->cd = c->unit_bytes == CD_FRAME;
    if (c->hunk_bytes == 0 || c->hunk_bytes > 1024 * 1024 || c->hunk_bytes % c->unit_bytes || (!c->cd && c->unit_bytes != DATA)) {
        fail(err, cap, "not a DVD or CD CHD");
        goto bad;
    }
    for (int i = 0; i < 4; i++) {
        bool cd_codec = c->codec[i] >= CODEC_CDZL;
        if (c->codec[i] != CODEC_NONE && cd_codec != c->cd) { fail(err, cap, "damaged CHD: codecs don't match its type"); goto bad; }
    }
    c->hunks = (uint32_t)((c->logical + c->hunk_bytes - 1) / c->hunk_bytes);
    c->hunk = malloc(c->hunk_bytes);
    c->cmp = malloc((size_t)c->hunk_bytes * 2);
    c->work = malloc(c->hunk_bytes);
    if (!c->hunk || !c->cmp || !c->work) { fail(err, cap, "out of memory"); goto bad; }
    if (c->cd) {
        if (!read_cd_track(c, be64(h + 48), err, cap)) goto bad;
    } else {
        c->s.size = c->logical;
    }
    if (!read_map(c, be64(h + 40), err, cap)) goto bad;
    return &c->s;
bad:
    image_close(&c->s);
    return NULL;
}

void chd_describe(storage *image, char *out, size_t cap)
{
    chd_image *c = (chd_image *)image;
    char list[32] = "";
    for (int i = 0; i < 4; i++)
        if (c->codec_tag[i][0]) {
            size_t l = strlen(list);
            snprintf(list + l, sizeof list - l, "%s%s", l ? " " : "", c->codec_tag[i]);
        }
    snprintf(out, cap, "%s, codecs %s, %u-byte hunks", c->cd ? "CD" : "DVD", list[0] ? list : "none (uncompressed)",
             (unsigned)c->hunk_bytes);
}
