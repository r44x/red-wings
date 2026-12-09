/* sceAtrac3plus: the system's ATRAC3 / ATRAC3plus decoder (background music). Signatures and error
   codes from the public SDK (pspsdk libatrac3.h); the file layout is RIFF WAVE: "fmt " (codec
   tag, channels, block size), "fact" (total samples, then two offsets), "smpl" (loop points),
   "data" (frames of the block size).

   ATRAC3plus is decoded here (formats/atrac3plus.c); ATRAC3 (0x1001) would stay silent, but the
   game's 153 tracks are all ATRAC3plus stereo (block sizes 376, 560 and 744). Sample positions
   (the play position, the loop points, the total) start at decoded sample "fact"+8, the larger
   of the two offsets: in every track of the game it is the smaller one plus 184, which looks like
   the decoder's own delay. A jump (a loop) restarts the decoder three frames early, so the overlap
   of the frames before the loop start is there (three frames give the same samples as decoding
   straight through, checked on the game's tracks). The game only uses whole files in memory (it
   imports no streaming calls). */
#include "machine/hle.h"
#include "core/thread.h"

#include <stdlib.h>

#include "formats/atrac3plus.h"

#define ATRAC_IDS 6
#define AT_PARAM_FAIL 0x80630001u
#define AT_NO_ATRACID 0x80630003u
#define AT_BAD_CODECTYPE 0x80630004u
#define AT_BAD_ATRACID 0x80630005u
#define AT_UNKNOWN_FORMAT 0x80630006u
#define AT_UNSET_DATA 0x80630010u
#define AT_ALLDATA_WAS_DECODED 0x80630024u
#define AT_ALLDATA_IS_ON_MEMORY 0xFFFFFFFFu   /* remain frames: -1 */

typedef struct {
    bool used, set;
    uint32_t codec;              /* 0x1000 ATRAC3plus, 0x1001 ATRAC3 */
    uint32_t buf, size;
    uint32_t channels, frame_samples;
    int32_t total;               /* samples */
    int32_t loop_start, loop_end;   /* -1: none */
    int32_t loops;               /* sceAtracSetLoopNum: -1 forever */
    int32_t pos;                 /* next sample */
    uint32_t data, data_len, block;   /* the frames: offset in the file, bytes, bytes per frame */
    int32_t skip;                /* decoded samples before sample 0 */
    a3p_dec *dec;                /* NULL: silent */
    int32_t frame;               /* the frame in pcm; -1 none */
    int16_t pcm[A3P_FRAME_SAMPLES * 2];
} atrac;

struct atrac_state { atrac id[ATRAC_IDS]; };

void atrac_create(psp *p) { p->atrac = calloc(1, sizeof *p->atrac); }

void atrac_destroy(psp *p)
{
    if (!p->atrac) return;
    for (int i = 0; i < ATRAC_IDS; i++) a3p_destroy(p->atrac->id[i].dec);
    free(p->atrac);
    p->atrac = NULL;
}

static atrac *atrac_of(psp *p, uint32_t id)
{
    atrac *a = p->atrac->id;
    if (id >= ATRAC_IDS || !a[id].used) { hle_ret(p, AT_BAD_ATRACID); return NULL; }
    return &a[id];
}

static uint32_t le32(const uint8_t *b) { return (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24; }

/* Reads the RIFF header: false if it isn't one. */
static bool parse(psp *p, atrac *a)
{
    const uint8_t *b = a->size >= 12 ? psp_ptr(p, a->buf, 12) : NULL;
    uint32_t off = 12;
    bool fmt = false;
    if (!b || memcmp(b, "RIFF", 4) || memcmp(b + 8, "WAVE", 4)) return false;
    a->loop_start = a->loop_end = -1;
    a->total = 0;
    a->skip = 0;
    a->data = a->data_len = a->block = 0;
    while (off + 8 <= a->size) {
        const uint8_t *c = psp_ptr(p, a->buf + off, 8);
        uint32_t len;
        if (!c) break;
        len = le32(c + 4);
        if (!memcmp(c, "fmt ", 4) && len >= 16) {
            const uint8_t *f = psp_ptr(p, a->buf + off + 8, 16);
            if (!f) return false;
            a->channels = (uint32_t)f[2] | (uint32_t)f[3] << 8;
            a->block = (uint32_t)f[12] | (uint32_t)f[13] << 8;
            fmt = true;
        } else if (!memcmp(c, "fact", 4) && len >= 4) {
            const uint8_t *f = psp_ptr(p, a->buf + off + 8, len >= 12 ? 12 : len >= 8 ? 8 : 4);
            if (f) a->total = (int32_t)le32(f);
            if (f && len >= 8) a->skip = (int32_t)le32(f + (len >= 12 ? 8 : 4));
        } else if (!memcmp(c, "smpl", 4) && len >= 60) {
            const uint8_t *f = psp_ptr(p, a->buf + off + 8, 60);
            if (f && le32(f + 28) > 0) {           /* the first loop: start and end samples */
                a->loop_start = (int32_t)le32(f + 44);
                a->loop_end = (int32_t)le32(f + 48);
            }
        } else if (!memcmp(c, "data", 4)) {
            a->data = off + 8;
            a->data_len = a->data >= a->size ? 0 : len < a->size - a->data ? len : a->size - a->data;
            break;
        }
        off += 8 + len + (len & 1);
    }
    if (!fmt || a->channels == 0 || a->channels > 2) return false;
    a->frame_samples = a->codec == 0x1000 ? 2048 : 1024;
    if (a->total <= 0) a->total = (int32_t)a->frame_samples;
    return true;
}

static void atrac_get_id(psp *p)
{
    atrac *a = p->atrac->id;
    if (ARG(0) != 0x1000 && ARG(0) != 0x1001) { hle_ret(p, AT_BAD_CODECTYPE); return; }
    for (uint32_t i = 0; i < ATRAC_IDS; i++) {
        if (a[i].used) continue;
        memset(&a[i], 0, sizeof a[i]);
        a[i].used = true;
        a[i].codec = ARG(0);
        hle_ret(p, i);
        return;
    }
    hle_ret(p, AT_NO_ATRACID);
}

static void atrac_release(psp *p)
{
    atrac *a = atrac_of(p, ARG(0));
    if (!a) return;
    a->used = false;
    a3p_destroy(a->dec);
    a->dec = NULL;
    hle_ret(p, 0);
}

static void atrac_set_data(psp *p)
{
    atrac *a = atrac_of(p, ARG(0));
    if (!a) return;
    a->buf = ARG(1);
    a->size = ARG(2);
    if (!parse(p, a)) { hle_ret(p, AT_UNKNOWN_FORMAT); return; }
    a->set = true;
    a->pos = 0;
    a->loops = 0;
    a->frame = -1;
    a3p_destroy(a->dec);
    a->dec = a->codec == 0x1000 && a->block && a->data_len >= a->block ? a3p_create((int)a->channels) : NULL;
    if (!a->dec) LOGW(SUB_MACHINE, "atrac %u: codec %X, block %u: no decoder, silent", ARG(0), a->codec, a->block);
    LOGD(SUB_MACHINE, "atrac %u: %u channel(s), %d samples, loop %d-%d, block %u", ARG(0), a->channels, a->total, a->loop_start, a->loop_end, a->block);
    hle_ret(p, 0);
}

static void atrac_set_loop_num(psp *p)
{
    atrac *a = atrac_of(p, ARG(0));
    if (!a) return;
    if (!a->set) { hle_ret(p, AT_UNSET_DATA); return; }
    a->loops = (int32_t)ARG(1);
    hle_ret(p, 0);
}

/* The end of the part being played: the loop end while loops remain, else the last sample. */
static int32_t play_end(const atrac *a)
{
    return a->loops != 0 && a->loop_end >= 0 ? a->loop_end + 1 : a->total;
}

/* the decoded frame f, or NULL (silence) past the data */
static const int16_t *frame(psp *p, atrac *a, int32_t f)
{
    if (!a->dec || f < 0 || (uint32_t)f >= a->data_len / a->block) return NULL;
    if (f == a->frame) return a->pcm;
    int32_t from = f;
    if (f != a->frame + 1) {   /* a jump: three frames before it fill the overlap */
        a3p_reset(a->dec);
        from = f >= 3 ? f - 3 : 0;
    }
    for (int32_t i = from; i <= f; i++) {
        const uint8_t *src = psp_ptr(p, a->buf + a->data + (uint32_t)i * a->block, a->block);
        if (!src || a3p_decode(a->dec, src, a->block, a->pcm)) memset(a->pcm, 0, sizeof a->pcm);
    }
    a->frame = f;
    return a->pcm;
}

/* n samples from pos as 16-bit little-endian, the channels interleaved */
static void fill(psp *p, atrac *a, uint8_t *o, int32_t pos, int32_t n)
{
    uint32_t ch = a->channels;
    for (int32_t k = 0; k < n;) {
        int64_t d = (int64_t)pos + k + a->skip;
        int32_t f = (int32_t)(d / A3P_FRAME_SAMPLES), at = (int32_t)(d % A3P_FRAME_SAMPLES);
        int32_t take = A3P_FRAME_SAMPLES - at < n - k ? A3P_FRAME_SAMPLES - at : n - k;
        const int16_t *src = frame(p, a, f);
        for (int32_t i = 0; i < take * (int32_t)ch; i++) {
            uint16_t v = src ? (uint16_t)src[at * (int32_t)ch + i] : 0;
            o[i * 2] = (uint8_t)v;
            o[i * 2 + 1] = (uint8_t)(v >> 8);
        }
        o += (size_t)take * ch * 2;
        k += take;
    }
}

static void atrac_decode(psp *p)
{
    atrac *a = atrac_of(p, ARG(0));
    int32_t n, end;
    if (!a) return;
    if (!a->set) { hle_ret(p, AT_UNSET_DATA); return; }
    end = play_end(a);
    if (a->pos >= end && !(a->loops != 0 && a->loop_end >= 0)) {
        if (ARG(2)) psp_w32(p, ARG(2), 0);
        if (ARG(3)) psp_w32(p, ARG(3), 1);
        hle_ret(p, AT_ALLDATA_WAS_DECODED);
        return;
    }
    n = end - a->pos;
    if (n > (int32_t)a->frame_samples) n = (int32_t)a->frame_samples;
    if (n < 0) n = 0;
    if (ARG(1)) {
        uint32_t bytes = (uint32_t)n * a->channels * 2u;
        uint8_t *o = psp_ptr(p, ARG(1), bytes);
        if (o) fill(p, a, o, a->pos, n);
    }
    a->pos += n;
    if (a->pos >= end && a->loops != 0 && a->loop_end >= 0) {   /* back to the loop start */
        a->pos = a->loop_start;
        if (a->loops > 0) a->loops--;
    }
    if (ARG(2)) psp_w32(p, ARG(2), (uint32_t)n);
    if (ARG(3)) psp_w32(p, ARG(3), a->pos >= play_end(a) && !(a->loops != 0 && a->loop_end >= 0) ? 1u : 0u);
    if (p->cpu->r[8]) psp_w32(p, p->cpu->r[8], AT_ALLDATA_IS_ON_MEMORY);   /* t0: remaining frames */
    hle_ret(p, 0);
}

static void atrac_get_remain_frame(psp *p)
{
    atrac *a = atrac_of(p, ARG(0));
    if (!a) return;
    if (!a->set) { hle_ret(p, AT_UNSET_DATA); return; }
    if (ARG(1)) psp_w32(p, ARG(1), AT_ALLDATA_IS_ON_MEMORY);
    hle_ret(p, 0);
}

static void atrac_get_next_sample(psp *p)
{
    atrac *a = atrac_of(p, ARG(0));
    int32_t n;
    if (!a) return;
    if (!a->set) { hle_ret(p, AT_UNSET_DATA); return; }
    n = play_end(a) - a->pos;
    if (n > (int32_t)a->frame_samples) n = (int32_t)a->frame_samples;
    if (ARG(1)) psp_w32(p, ARG(1), (uint32_t)(n < 0 ? 0 : n));
    hle_ret(p, 0);
}

static void atrac_get_sound_sample(psp *p)
{
    atrac *a = atrac_of(p, ARG(0));
    if (!a) return;
    if (!a->set) { hle_ret(p, AT_UNSET_DATA); return; }
    if (ARG(1)) psp_w32(p, ARG(1), (uint32_t)(a->total - 1));
    if (ARG(2)) psp_w32(p, ARG(2), (uint32_t)a->loop_start);
    if (ARG(3)) psp_w32(p, ARG(3), (uint32_t)a->loop_end);
    hle_ret(p, 0);
}

static void atrac_get_output_channel(psp *p)
{
    atrac *a = atrac_of(p, ARG(0));
    if (!a) return;
    if (!a->set) { hle_ret(p, AT_UNSET_DATA); return; }
    if (ARG(1)) psp_w32(p, ARG(1), a->channels);
    hle_ret(p, 0);
}

/* whole files in memory never need a second buffer */
static void atrac_is_second_buffer_needed(psp *p)
{
    atrac *a = atrac_of(p, ARG(0));
    if (!a) return;
    hle_ret(p, a->set ? 0 : AT_UNSET_DATA);
}

static void atrac_decode_timed(psp *p)
{
    uint64_t t0 = p->slow_ns ? rw_now_ns() : 0;
    atrac_decode(p);
    if (t0) p->prof_at3_ns += rw_now_ns() - t0;
}

const hle_entry hle_atrac_table[] = {
    {"sceAtracGetAtracID", atrac_get_id},
    {"sceAtracReleaseAtracID", atrac_release},
    {"sceAtracSetData", atrac_set_data},
    {"sceAtracSetLoopNum", atrac_set_loop_num},
    {"sceAtracDecodeData", atrac_decode_timed},
    {"sceAtracGetRemainFrame", atrac_get_remain_frame},
    {"sceAtracGetNextSample", atrac_get_next_sample},
    {"sceAtracGetSoundSample", atrac_get_sound_sample},
    {"sceAtracGetOutputChannel", atrac_get_output_channel},
    {"sceAtracIsSecondBufferNeeded", atrac_is_second_buffer_needed},
    {NULL, NULL},
};
