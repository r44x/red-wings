/* scePsmfPlayer, the movie player (libpsmfplayer.prx in USRDIR/module, modelled here). The NIDs'
 * names come from the public NID lists (235D8787 scePsmfPlayerCreate, 46F61F8B GetVideoData, ...);
 * what each does comes from how the game drives them (EU +10FD7C, +1107DC, +110D5C, +110EF8):
 *
 * - status (F8EF08A6): 1 after create (235D8787), 2 after the file is set (3D6D25A9), 4 while
 *   playing (after start 95A84EE5), 0x200 once finished. To tear down, the game calls stop
 *   (1078C008, 4 or 0x200 -> 2), release (E792CD94, 2 -> 1) and delete (9B71A274, 1 -> gone).
 * - config (1E57A8E7): mode 0 is looping (the game sets 1, no loop), mode 1 the pixel type (the
 *   game sets 3, ABGR8888).
 * - a periodic handler (registered at +110E4C) calls update (A0B8CA55) while the status is 4; after
 *   each one the game asks for a frame (46F61F8B) with { frameWidth, displaybuf, displaypts },
 *   alternating two buffers of 512 x 272, then draws it as a texture (+11095C).
 * - 0x8061600C is "no data" (the game stores it at +110FDC): no frame yet, or no sound left.
 * - the sound is pulled: the game's mixer (+110B9C) copies from a block of 0x800 stereo samples
 *   at +52 of its movie object and, when that runs out, asks audio data (B9848A74) for the next
 *   block; on an error it leaves silence. Each block here is the next ATRAC3plus frame of the
 *   movie (formats/atrac3plus.c), 2048 samples, 16-bit stereo.
 *
 * With psp.skip_movies (--skip-movies) every movie finishes as it starts, as if skipped at once:
 * scripted runs keep the timing they were written for. Otherwise the movie is decoded here
 * (formats/h264.c) on guest time: frame k is shown from k * 1001/30000 s
 * after start (PSMF video is 29.97 fps: the PTS steps are 3003 ticks of 90 kHz). */
#include "machine/hle.h"

#include <stdlib.h>
#include <string.h>

#include "formats/atrac3plus.h"
#include "formats/h264.h"
#include "formats/psmf.h"

#define PSMF_NO_DATA 0x8061600Cu
#define FRAME_TICKS 3003u   /* 90 kHz ticks per frame */

struct psmf_player {
    uint32_t status;
    int loop, pixel;          /* config: loop mode (0 loops), pixel type (3 = 8888) */
    psmf_video v;
    h264_dec *dec;
    int frames;               /* from the header's start and end times */
    int next_au, shown;       /* access units decoded, pictures out */
    uint64_t start_ns;
    int64_t pts0;
    a3p_dec *adec;            /* the sound: NULL if the movie has none */
    size_t apos;              /* next frame header in v.audio */
};

static void close_movie(struct psmf_player *m)
{
    h264_destroy(m->dec);
    m->dec = NULL;
    a3p_destroy(m->adec);
    m->adec = NULL;
    psmf_free(&m->v);
}

/* the channels of the movie's sound, from its first frame header; 0 if there is none */
static int audio_channels(const psmf_video *v)
{
    if (v->audio_len < 8 || v->audio[0] != 0x0F || v->audio[1] != 0xD0) return 0;
    int ch = (v->audio[2] << 8 | v->audio[3]) >> 10 & 7;
    return ch == 1 || ch == 2 ? ch : 0;
}

void psmf_destroy(psp *p)
{
    if (!p->psmf) return;
    close_movie(p->psmf);
    free(p->psmf);
    p->psmf = NULL;
}

static struct psmf_player *player(psp *p)
{
    if (!p->psmf) p->psmf = calloc(1, sizeof *p->psmf);
    return p->psmf;
}

static void psmf_create(psp *p)
{
    struct psmf_player *m = player(p);
    if (!m) { hle_ret(p, 0x80000022u); return; }
    close_movie(m);
    memset(m, 0, sizeof *m);
    m->status = 1;
    m->pixel = 3;
    m->loop = 1;
    hle_ret(p, 0);
}

static void psmf_config(psp *p)
{
    struct psmf_player *m = player(p);
    if (m && ARG(1) == 0) m->loop = (int)ARG(2) == 0 ? 0 : 1;
    if (m && ARG(1) == 1) m->pixel = (int)ARG(2);
    hle_ret(p, 0);
}

static uint32_t be32(const uint8_t *b) { return (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3]; }

static void psmf_set_file(psp *p)
{
    struct psmf_player *m = player(p);
    char path[128];
    size_t n = 0;
    psp_str(p, ARG(1), path, sizeof path);
    if (!m) { hle_ret(p, 0x80000022u); return; }
    close_movie(m);
    m->status = 2;
    if (p->skip_movies) {
        LOGI(SUB_MACHINE, "movie %s: skipped (--skip-movies)", path);
        hle_ret(p, 0);
        return;
    }
    uint8_t *f = io_read_disc_file(p, path, &n);
    if (!f || psmf_demux(f, n, &m->v) != 0) {
        LOGW(SUB_MACHINE, "movie %s: can't read it as PSMF, skipped", path);
    } else {
        /* +0x50: the presentation start time, +0x54 its end (90 kHz) */
        uint32_t t0 = n >= 0x58 ? be32(f + 0x50) : 0, t1 = n >= 0x58 ? be32(f + 0x54) : 0;
        m->frames = t1 > t0 ? (int)((t1 - t0 + FRAME_TICKS / 2) / FRAME_TICKS) : m->v.n_au;
        m->pts0 = t0;
        m->dec = h264_create();
        int ch = audio_channels(&m->v);
        if (ch) m->adec = a3p_create(ch);
        LOGI(SUB_MACHINE, "movie %s: %d frames (%.1f s), %s", path, m->frames, m->frames * 1001.0 / 30000.0,
             m->adec ? (ch == 2 ? "stereo sound" : "mono sound") : m->v.audio_len ? "sound in an unknown layout, silent" : "no sound");
    }
    free(f);
    hle_ret(p, 0);
}

static void psmf_info(psp *p)
{
    struct psmf_player *m = player(p);
    uint32_t a = ARG(1);
    if (m && a) {   /* lengthTS, video streams, audio streams, PCM streams, player version */
        psp_w32(p, a, (uint32_t)m->frames * FRAME_TICKS);
        psp_w32(p, a + 4, 1);
        psp_w32(p, a + 8, m->v.audio_len ? 1 : 0);
        psp_w32(p, a + 12, 0);
        psp_w32(p, a + 16, 1);
    }
    hle_ret(p, 0);
}

static void psmf_start(psp *p)
{
    struct psmf_player *m = player(p);
    if (!m) { hle_ret(p, 0x80000022u); return; }
    m->next_au = m->shown = 0;
    m->apos = 0;
    if (m->adec) a3p_reset(m->adec);
    m->start_ns = p->now_ns;
    m->status = m->dec && !p->skip_movies ? 4 : 0x200;
    hle_ret(p, 0);
}

static void psmf_status(psp *p) { hle_ret(p, p->psmf ? p->psmf->status : 0); }

/* frames due by now: the first at once, then one every 1001/30000 s */
static int due(const psp *p, const struct psmf_player *m)
{
    uint64_t ns = p->now_ns - m->start_ns;
    return (int)(ns * 3 / 100100000u) + 1;   /* ns * 30000 / (1001 * 1e9) */
}

static void psmf_update(psp *p)
{
    struct psmf_player *m = p->psmf;
    if (m && m->status == 4 && due(p, m) > m->frames) {
        if (m->loop == 0) {
            m->start_ns = p->now_ns;
            m->next_au = m->shown = 0;
            m->apos = 0;
            if (m->adec) a3p_reset(m->adec);
            h264_destroy(m->dec);
            m->dec = h264_create();
        } else {
            m->status = 0x200;
        }
    }
    hle_ret(p, 0);
}

/* decodes until the picture due now is out; false if there is none */
static bool catch_up(psp *p, struct psmf_player *m)
{
    int want = due(p, m);
    while (m->shown < want && m->next_au < m->v.n_au) {
        size_t a = m->v.au[m->next_au], b = m->v.au[m->next_au + 1];
        int r = h264_decode(m->dec, m->v.es + a, b - a);
        m->next_au++;
        if (r < 0) {
            LOGW(SUB_MACHINE, "movie: access unit %d doesn't decode, the movie stops", m->next_au - 1);
            m->next_au = m->v.n_au;
            break;
        }
        m->shown += r;
    }
    return m->shown > 0;
}

static void psmf_video_data(psp *p)
{
    struct psmf_player *m = p->psmf;
    uint32_t vd = ARG(1);
    int w, h;
    if (!m || !m->dec || (m->status != 4 && m->status != 0x200) || !vd || !catch_up(p, m) ||
        !h264_picture_size(m->dec, &w, &h)) {
        hle_ret(p, PSMF_NO_DATA);
        return;
    }
    uint32_t fw = psp_r32(p, vd), buf = psp_r32(p, vd + 4);
    if (fw == 0) fw = 512;
    int bpp = m->pixel == 3 ? 4 : 2;
    bool whole = (int)fw >= w;   /* every column fits in the buffer's rows */
    if (!whole) w = (int)fw;
    uint8_t *dst = psp_ptr(p, buf, fw * (uint32_t)bpp * (uint32_t)h);
    if (!dst) { hle_ret(p, PSMF_NO_DATA); return; }
    if (bpp == 4 && whole) {   /* 8888, R in the low byte: the decoder's own layout, written in place */
        h264_to_rgba(m->dec, dst, (int)fw * 4);
        psp_w32(p, vd + 8, (uint32_t)(m->pts0 + (int64_t)(m->shown - 1) * FRAME_TICKS));
        hle_ret(p, 0);
        return;
    }
    uint8_t *rgba = malloc((size_t)w * h * 4 + 4 * 1024);
    if (!rgba) { hle_ret(p, PSMF_NO_DATA); return; }
    h264_to_rgba(m->dec, rgba, w * 4);
    for (int y = 0; y < h; y++) {
        const uint8_t *s = rgba + (size_t)y * w * 4;
        uint8_t *o = dst + (size_t)y * fw * bpp;
        if (bpp == 4) {   /* 8888, cut to a narrower buffer */
            memcpy(o, s, (size_t)w * 4);
            continue;
        }
        for (int x = 0; x < w; x++) {
            int r = s[x * 4], g = s[x * 4 + 1], b = s[x * 4 + 2];
            uint16_t v;
            if (m->pixel == 0) v = (uint16_t)(r >> 3 | (g >> 2) << 5 | (b >> 3) << 11);                 /* 5650 */
            else if (m->pixel == 1) v = (uint16_t)(r >> 3 | (g >> 3) << 5 | (b >> 3) << 10 | 0x8000);  /* 5551 */
            else v = (uint16_t)(r >> 4 | (g >> 4) << 4 | (b >> 4) << 8 | 0xF000);                     /* 4444 */
            o[x * 2] = (uint8_t)v;
            o[x * 2 + 1] = (uint8_t)(v >> 8);
        }
    }
    free(rgba);
    psp_w32(p, vd + 8, (uint32_t)(m->pts0 + (int64_t)(m->shown - 1) * FRAME_TICKS));
    hle_ret(p, 0);
}

/* the next 2048 stereo samples of the movie's sound at ARG(1) */
static void psmf_audio_data(psp *p)
{
    struct psmf_player *m = p->psmf;
    const uint8_t *a = m && m->adec ? m->v.audio + m->apos : NULL;
    if (!a || m->status != 4 || m->apos + 8 > m->v.audio_len || a[0] != 0x0F || a[1] != 0xD0) {
        hle_ret(p, PSMF_NO_DATA);
        return;
    }
    size_t len = (size_t)(((a[2] << 8 | a[3]) & 0x3FF) + 1) * 8;
    uint8_t *dst = psp_ptr(p, ARG(1), A3P_FRAME_SAMPLES * 4);
    if (!dst || m->apos + 8 + len > m->v.audio_len) {
        hle_ret(p, PSMF_NO_DATA);
        return;
    }
    int16_t pcm[A3P_FRAME_SAMPLES * 2];
    int ch = audio_channels(&m->v);
    if (a3p_decode(m->adec, a + 8, len, pcm)) LOGD(SUB_MACHINE, "movie: sound frame at %zu doesn't decode, silent", m->apos);
    m->apos += 8 + len;
    for (int i = 0; i < A3P_FRAME_SAMPLES; i++) {   /* 16-bit little-endian, left then right */
        int16_t l = pcm[i * ch], r = pcm[i * ch + ch - 1];
        dst[i * 4] = (uint8_t)l;
        dst[i * 4 + 1] = (uint8_t)((uint16_t)l >> 8);
        dst[i * 4 + 2] = (uint8_t)r;
        dst[i * 4 + 3] = (uint8_t)((uint16_t)r >> 8);
    }
    hle_ret(p, 0);
}

static void psmf_pts(psp *p)
{
    struct psmf_player *m = p->psmf;
    if (!m || m->shown == 0) { hle_ret(p, PSMF_NO_DATA); return; }
    if (ARG(1)) psp_w32(p, ARG(1), (uint32_t)(m->pts0 + (int64_t)(m->shown - 1) * FRAME_TICKS));
    hle_ret(p, 0);
}

static void psmf_stop(psp *p) { if (p->psmf) p->psmf->status = 2; hle_ret(p, 0); }

static void psmf_release(psp *p)
{
    if (p->psmf) { close_movie(p->psmf); p->psmf->status = 1; }
    hle_ret(p, 0);
}

static void psmf_delete(psp *p)
{
    if (p->psmf) { close_movie(p->psmf); p->psmf->status = 0; }
    hle_ret(p, 0);
}

const hle_entry hle_psmf_table[] = {
    {"scePsmfPlayerCreate", psmf_create},
    {"scePsmfPlayerConfigPlayer", psmf_config},
    {"scePsmfPlayerSetPsmf", psmf_set_file},
    {"scePsmfPlayerGetPsmfInfo", psmf_info},
    {"scePsmfPlayerStart", psmf_start},
    {"scePsmfPlayerGetCurrentStatus", psmf_status},
    {"scePsmfPlayerUpdate", psmf_update},
    {"scePsmfPlayerGetVideoData", psmf_video_data},
    {"scePsmfPlayerGetAudioData", psmf_audio_data},
    {"scePsmfPlayerGetCurrentPts", psmf_pts},
    {"scePsmfPlayerStop", psmf_stop},
    {"scePsmfPlayerReleasePsmf", psmf_release},
    {"scePsmfPlayerDelete", psmf_delete},
    {NULL, NULL},
};
