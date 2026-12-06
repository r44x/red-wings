/* sceSasCore: the software mixer of the system's sound library: 32 voices of VAG ADPCM or 16-bit
   PCM, an ADSR envelope each, mixed a grain of samples at a time into a 16-bit stereo buffer.
   Argument layouts from the public homebrew documentation of libsas.

   VAG is the PlayStation SPU's ADPCM, described in the public SPU documentation (psx-spx):
   16-byte blocks of 28 samples, byte 0 = shift (bits 0-3) and filter (bits 4-6), byte 1 = flags
   (bit 0 end, bit 1 repeat, bit 2 loop start), then 14 bytes of 4-bit samples, low nibble first.
   The envelope is the SPU's ADSR too (same documentation): SetSimpleADSR passes the SPU's two
   ADSR words, which the game uses (0x800F / 0x9FE0: instant attack, full sustain, fastest
   release). Volumes are 0..0x1000; __sceSasCoreWithMix scales what the buffer holds (the game's
   music, decoded by sceAtrac) by its two volumes and adds the voices. Reverb is not applied. */
#include "machine/hle.h"

#include <stdlib.h>

#define SAS_VOICES 32
#define VAG_BLOCK 16
#define VAG_SAMPLES 28
#define ENV_MAX 0x7FFF

enum { ENV_ATTACK, ENV_DECAY, ENV_SUSTAIN, ENV_RELEASE, ENV_OFF };

typedef struct {
    bool on, ended, paused, pcm, loop;
    uint32_t addr, size;     /* VAG data (bytes) or PCM (samples) */
    uint32_t pitch;          /* 0x1000 = one source sample per output sample */
    int32_t vol[4];          /* left, right, effect left, effect right */
    /* playback */
    uint32_t block, loop_block;   /* VAG: the next block to decode, where repeat goes back to */
    int16_t buf[VAG_SAMPLES];     /* the decoded block (VAG) */
    int bufpos, buflen;           /* next sample in buf, samples in buf */
    int32_t hist1, hist2;         /* the ADPCM filter's last two samples */
    uint32_t pcmpos;              /* PCM: next sample */
    bool last_block;              /* the decoded block ended the data */
    int32_t cur, prev;            /* the source samples interpolated between */
    uint32_t frac;                /* 0..0xFFF between prev and cur */
    /* envelope (SPU ADSR) */
    uint32_t adsr1, adsr2;
    int env_phase;
    int32_t env;                  /* 0..0x7FFF */
    int32_t env_wait;             /* samples until the next step */
} sas_voice;

struct sas {
    bool inited;
    uint32_t core, grain, voices, out_mode, rate;
    sas_voice v[SAS_VOICES];
};

void sas_create(psp *p) { p->sas = calloc(1, sizeof *p->sas); }
void sas_destroy(psp *p) { free(p->sas); p->sas = NULL; }

static sas_voice *voice(psp *p, uint32_t n)
{
    if (n >= SAS_VOICES) { psp_stop(p, "sceSas: voice %u (there are %d)", n, SAS_VOICES); return NULL; }
    return &p->sas->v[n];
}

/* ---- the SPU envelope: rate = shift << 2 | step; a step every 1 << max(0, shift - 11) samples
   of (7 - step) << max(0, 11 - shift) up, or (-8 + step) << ... down; exponential increase is 4x
   slower above 0x6000, exponential decrease scales the step by the level. Rate 0x7F holds. ---- */

static void env_step(sas_voice *v, int rate, bool decrease, bool expo)
{
    int shift = rate >> 2, st = rate & 3, cycles, step;
    if (rate >= 0x7F) return;
    if (v->env_wait > 0) { v->env_wait--; return; }
    cycles = 1 << (shift > 11 ? shift - 11 : 0);
    step = (decrease ? -8 + st : 7 - st) << (shift < 11 ? 11 - shift : 0);
    if (expo && !decrease && v->env > 0x6000) cycles *= 4;
    if (expo && decrease) step = (int)((int64_t)step * v->env >> 15);
    v->env += step;
    if (v->env < 0) v->env = 0;
    if (v->env > ENV_MAX) v->env = ENV_MAX;
    v->env_wait = cycles - 1;
}

static void env_tick(sas_voice *v)
{
    uint32_t a1 = v->adsr1, a2 = v->adsr2;
    switch (v->env_phase) {
    case ENV_ATTACK:
        env_step(v, (int)(a1 >> 8 & 0x7F), false, a1 >> 15 & 1);
        if (v->env >= ENV_MAX) { v->env_phase = ENV_DECAY; v->env_wait = 0; }
        break;
    case ENV_DECAY: {
        int32_t sl = (int32_t)((a1 & 0xF) + 1) * 0x800;
        if (sl > ENV_MAX) sl = ENV_MAX;
        if (v->env <= sl) { v->env_phase = ENV_SUSTAIN; v->env_wait = 0; break; }
        env_step(v, (int)(a1 >> 4 & 0xF) << 2, true, true);
        break;
    }
    case ENV_SUSTAIN: env_step(v, (int)(a2 >> 6 & 0x7F), a2 >> 14 & 1, a2 >> 15 & 1); break;
    case ENV_RELEASE:
        env_step(v, (int)(a2 & 0x1F) << 2, true, a2 >> 5 & 1);
        if (v->env == 0) { v->env_phase = ENV_OFF; v->ended = true; }
        break;
    default: break;
    }
}

/* ---- sources ---- */

static const int vag_f0[5] = {0, 60, 115, 98, 122}, vag_f1[5] = {0, 0, -52, -55, -60};

/* Decodes the next block into buf; false when there is no more data. */
static bool vag_block(psp *p, sas_voice *v)
{
    const uint8_t *b;
    int shift, filter, flags;
    if (v->last_block || (v->block + 1) * VAG_BLOCK > v->size) return false;
    b = psp_ptr(p, v->addr + v->block * VAG_BLOCK, VAG_BLOCK);
    if (!b) return false;
    shift = b[0] & 0xF;
    filter = b[0] >> 4 & 7;
    flags = b[1];
    if (shift > 12) shift = 9;   /* SPU documentation: shift 13-15 act as 9 */
    if (filter > 4) filter = 4;
    if (flags & 4) v->loop_block = v->block;
    for (int i = 0; i < VAG_SAMPLES; i++) {
        int nib = b[2 + i / 2] >> (i & 1 ? 4 : 0) & 0xF;
        int32_t s = (int32_t)((uint32_t)(nib << 12) << 16) >> 16 >> shift;   /* sign-extend the nibble */
        s += (v->hist1 * vag_f0[filter] + v->hist2 * vag_f1[filter] + 32) >> 6;
        if (s > 32767) s = 32767;
        if (s < -32768) s = -32768;
        v->hist2 = v->hist1;
        v->hist1 = s;
        v->buf[i] = (int16_t)s;
    }
    v->bufpos = 0;
    v->buflen = VAG_SAMPLES;
    v->block++;
    if (flags & 1) {
        /* end: repeat goes back to the loop start. The data decides, not SetVoice's loop argument:
           the game passes 1 for every voice, one-shot effects too (their last block has flag 1,
           then a silent block flagged 7: end, repeat and start in one block, which ends too). */
        if ((flags & 2) && flags != 7) v->block = v->loop_block;
        else v->last_block = true;
    }
    return true;
}

/* The next source sample; false at the end of the data. */
static bool next_sample(psp *p, sas_voice *v, int32_t *out)
{
    if (v->pcm) {
        const uint8_t *s;
        if (v->pcmpos >= v->size) {
            if (!v->loop || !v->size) return false;
            v->pcmpos = 0;
        }
        s = psp_ptr(p, v->addr + v->pcmpos * 2u, 2);
        if (!s) return false;
        v->pcmpos++;
        *out = (int16_t)(s[0] | s[1] << 8);
        return true;
    }
    if (v->bufpos >= v->buflen && !vag_block(p, v)) return false;
    *out = v->buf[v->bufpos++];
    return true;
}

static void voice_start(sas_voice *v)
{
    v->on = true;
    v->ended = false;
    v->block = v->loop_block = 0;
    v->bufpos = v->buflen = 0;
    v->hist1 = v->hist2 = 0;
    v->pcmpos = 0;
    v->last_block = false;
    v->cur = v->prev = 0;
    v->frac = 0x1000;   /* the first output sample fetches the first source sample */
    v->env = 0;
    v->env_wait = 0;
    v->env_phase = ENV_ATTACK;
}

/* Adds n samples of the voice to mix (stereo int32). */
static void voice_mix(psp *p, sas_voice *v, int32_t *mix, uint32_t n)
{
    for (uint32_t i = 0; i < n && !v->ended; i++) {
        int32_t s;
        while (v->frac >= 0x1000) {
            v->frac -= 0x1000;
            v->prev = v->cur;
            if (!next_sample(p, v, &v->cur)) { v->ended = true; v->env = 0; v->env_phase = ENV_OFF; break; }
        }
        if (v->ended) break;
        s = v->prev + (int32_t)((int64_t)(v->cur - v->prev) * (int32_t)v->frac >> 12);
        s = (int32_t)((int64_t)s * v->env >> 15);
        mix[2 * i] += s * v->vol[0] >> 12;
        mix[2 * i + 1] += s * v->vol[1] >> 12;
        env_tick(v);
        v->frac += v->pitch;
    }
}

/* ---- the library ---- */

static void sas_init(psp *p)
{
    struct sas *s = p->sas;
    memset(s, 0, sizeof *s);
    s->inited = true;
    s->core = ARG(0);
    s->grain = ARG(1);
    s->voices = ARG(2);
    s->out_mode = ARG(3);
    s->rate = ARG(4);
    for (int i = 0; i < SAS_VOICES; i++) {
        s->v[i].pitch = 0x1000;
        s->v[i].ended = true;
        s->v[i].env_phase = ENV_OFF;
        s->v[i].adsr1 = 0x800F;   /* the SPU's usual defaults: instant attack, full sustain */
        s->v[i].adsr2 = 0x1FC0;
    }
    hle_ret(p, 0);
}

static void sas_mix(psp *p, bool with_mix)
{
    struct sas *s = p->sas;
    uint32_t out = ARG(1), n = s->grain;
    bool mono = s->out_mode != 0;
    int32_t *mix;
    uint8_t *o;
    if (!n || n > 2048) { psp_stop(p, "sceSas: grain %u", n); return; }
    o = psp_ptr(p, out, n * (mono ? 2u : 4u));
    mix = calloc(n * 2u, sizeof *mix);
    if (!o || !mix) { free(mix); hle_ret(p, 0); return; }
    if (with_mix) {   /* what the buffer holds, scaled by the two volumes (0x1000 = 1) */
        int32_t lv = (int32_t)ARG(2), rv = (int32_t)ARG(3);
        for (uint32_t i = 0; i < n; i++) {
            if (mono) mix[2 * i] = (int16_t)(o[2 * i] | o[2 * i + 1] << 8) * lv >> 12;
            else {
                mix[2 * i] = (int16_t)(o[4 * i] | o[4 * i + 1] << 8) * lv >> 12;
                mix[2 * i + 1] = (int16_t)(o[4 * i + 2] | o[4 * i + 3] << 8) * rv >> 12;
            }
        }
    }
    for (int i = 0; i < SAS_VOICES; i++) {
        sas_voice *v = &s->v[i];
        if (v->on && !v->paused && !v->ended) voice_mix(p, v, mix, n);
    }
    for (uint32_t i = 0; i < n; i++) {
        int32_t l = mix[2 * i], r = mix[2 * i + 1];
        l = l < -32768 ? -32768 : l > 32767 ? 32767 : l;
        r = r < -32768 ? -32768 : r > 32767 ? 32767 : r;
        if (mono) { o[2 * i] = (uint8_t)l; o[2 * i + 1] = (uint8_t)((uint32_t)l >> 8); }
        else {
            o[4 * i] = (uint8_t)l; o[4 * i + 1] = (uint8_t)((uint32_t)l >> 8);
            o[4 * i + 2] = (uint8_t)r; o[4 * i + 3] = (uint8_t)((uint32_t)r >> 8);
        }
    }
    free(mix);
    hle_ret(p, 0);
}

static void sas_core(psp *p) { sas_mix(p, false); }
static void sas_core_with_mix(psp *p) { sas_mix(p, true); }

static void sas_set_voice(psp *p)
{
    sas_voice *v = voice(p, ARG(1));
    if (!v) return;
    v->addr = ARG(2);
    v->size = ARG(3);
    v->loop = ARG(4) != 0;
    v->pcm = false;
    hle_ret(p, 0);
}

static void sas_set_voice_pcm(psp *p)
{
    sas_voice *v = voice(p, ARG(1));
    if (!v) return;
    v->addr = ARG(2);
    v->size = ARG(3);
    v->loop = ARG(4) != 0;
    v->pcm = true;
    hle_ret(p, 0);
}

static void sas_set_pitch(psp *p)
{
    sas_voice *v = voice(p, ARG(1));
    if (!v) return;
    v->pitch = ARG(2) & 0x7FFF;
    hle_ret(p, 0);
}

static void sas_set_volume(psp *p)
{
    sas_voice *v = voice(p, ARG(1));
    if (!v) return;
    for (int i = 0; i < 4; i++) v->vol[i] = (int32_t)ARG(2 + i);
    hle_ret(p, 0);
}

static void sas_set_key_on(psp *p)
{
    sas_voice *v = voice(p, ARG(1));
    if (!v) return;
    voice_start(v);
    hle_ret(p, 0);
}

static void sas_set_key_off(psp *p)
{
    sas_voice *v = voice(p, ARG(1));
    if (!v) return;
    if (v->on && !v->ended) { v->env_phase = ENV_RELEASE; v->env_wait = 0; }
    v->on = false;
    hle_ret(p, 0);
}

/* A voice counts as ended once its data or its release is over; one that is keyed off but
   still releasing keeps mixing (on is false, ended not yet). */
static bool voice_live(const sas_voice *v) { return !v->ended && (v->on || v->env_phase == ENV_RELEASE); }

static void sas_get_end_flag(psp *p)
{
    uint32_t f = 0;
    for (int i = 0; i < SAS_VOICES; i++) if (!voice_live(&p->sas->v[i])) f |= 1u << i;
    hle_ret(p, f);
}

/* the envelope as the library reports it: 0..0x40000000 */
static uint32_t env_height(const sas_voice *v) { return voice_live(v) ? (uint32_t)v->env << 15 : 0; }

static void sas_get_envelope_height(psp *p)
{
    sas_voice *v = voice(p, ARG(1));
    if (!v) return;
    hle_ret(p, env_height(v));
}

static void sas_get_all_envelope_heights(psp *p)
{
    for (int i = 0; i < SAS_VOICES; i++) psp_w32(p, ARG(1) + 4u * (uint32_t)i, env_height(&p->sas->v[i]));
    hle_ret(p, 0);
}

static void sas_get_pause_flag(psp *p)
{
    uint32_t f = 0;
    for (int i = 0; i < SAS_VOICES; i++) if (p->sas->v[i].paused) f |= 1u << i;
    hle_ret(p, f);
}

static void sas_set_pause(psp *p)
{
    for (int i = 0; i < SAS_VOICES; i++) if (ARG(1) >> i & 1) p->sas->v[i].paused = ARG(2) != 0;
    hle_ret(p, 0);
}

static void sas_set_simple_adsr(psp *p)
{
    sas_voice *v = voice(p, ARG(1));
    if (!v) return;
    v->adsr1 = ARG(2) & 0xFFFF;
    v->adsr2 = ARG(3) & 0xFFFF;
    hle_ret(p, 0);
}

static void sas_set_grain(psp *p) { p->sas->grain = ARG(1); hle_ret(p, 0); }
static void sas_get_grain(psp *p) { hle_ret(p, p->sas->grain); }
static void sas_set_output_mode(psp *p) { p->sas->out_mode = ARG(1); hle_ret(p, 0); }
static void sas_get_output_mode(psp *p) { hle_ret(p, p->sas->out_mode); }
/* the full ADSR form, noise, reverb: accepted, not applied (the game uses SetSimpleADSR) */
static void sas_accept(psp *p) { hle_ret(p, 0); }

const hle_entry hle_sas_table[] = {
    {"__sceSasInit", sas_init},
    {"__sceSasCore", sas_core},
    {"__sceSasCoreWithMix", sas_core_with_mix},
    {"__sceSasSetVoice", sas_set_voice},
    {"__sceSasSetVoicePCM", sas_set_voice_pcm},
    {"__sceSasSetPitch", sas_set_pitch},
    {"__sceSasSetVolume", sas_set_volume},
    {"__sceSasSetKeyOn", sas_set_key_on},
    {"__sceSasSetKeyOff", sas_set_key_off},
    {"__sceSasGetEndFlag", sas_get_end_flag},
    {"__sceSasGetEnvelopeHeight", sas_get_envelope_height},
    {"__sceSasGetAllEnvelopeHeights", sas_get_all_envelope_heights},
    {"__sceSasGetPauseFlag", sas_get_pause_flag},
    {"__sceSasSetPause", sas_set_pause},
    {"__sceSasSetGrain", sas_set_grain},
    {"__sceSasGetGrain", sas_get_grain},
    {"__sceSasSetOutputmode", sas_set_output_mode},
    {"__sceSasGetOutputmode", sas_get_output_mode},
    {"__sceSasSetSimpleADSR", sas_set_simple_adsr},
    {"__sceSasSetADSR", sas_accept},
    {"__sceSasSetADSRmode", sas_accept},
    {"__sceSasSetSL", sas_accept},
    {"__sceSasSetNoise", sas_accept},
    {"__sceSasRevType", sas_accept},
    {"__sceSasRevParam", sas_accept},
    {"__sceSasRevEVOL", sas_accept},
    {"__sceSasRevVON", sas_accept},
    {NULL, NULL},
};
