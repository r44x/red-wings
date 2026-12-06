/* The ATRAC3plus decoder on mono frames built here bit by bit: a frame with one tone (a sine wave
   in the lowest subband) must come out as a steady sine at its frequency and coded level, one
   with a single spectral line as sound below a few hundred hertz, a muted one as silence; broken
   frames are refused. The decoder's output on real files was compared with FFmpeg's (DESIGN.md,
   "Music"); no game data here. */
#include "test.h"

#include "formats/atrac3plus.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>

typedef struct { uint8_t b[256]; size_t bits; } bw;

static void put(bw *w, uint32_t v, int n)
{
    while (n-- > 0) {
        if ((v >> n) & 1) w->b[w->bits >> 3] |= (uint8_t)(0x80 >> (w->bits & 7));
        w->bits++;
    }
}

/* the header of a mono frame with one quantisation unit of word length wl (0: none) */
static void head(bw *w, int wl, int mute)
{
    put(w, 0, 1);    /* start bit */
    put(w, 0, 2);    /* a mono channel unit */
    put(w, 0, 5);    /* one quantisation unit */
    put(w, (uint32_t)mute, 1);
    put(w, 0, 2);    /* word lengths coded directly */
    put(w, (uint32_t)wl, 3);
}

/* window shapes (all sine), no gain control */
static void middle(bw *w)
{
    put(w, 0, 1);
    put(w, 0, 1);
}

static void tail(bw *w)
{
    put(w, 0, 1);    /* no global noise */
    put(w, 3, 2);    /* end of the channel units */
}

/* one tone: frequency index 512 in subband 0, amplitude index amp, phase 0, all frame long */
static void tone_frame(bw *w, int amp)
{
    head(w, 0, 0);
    middle(w);
    put(w, 1, 1);    /* tones present */
    put(w, 1, 1);    /* amplitude per wave */
    put(w, 0, 1);    /* one band: the code of 0 in the band-count book is "0" */
    put(w, 0, 1);    /* no start point */
    put(w, 0, 1);    /* no stop point */
    put(w, 0, 1);    /* counts coded directly */
    put(w, 1, 4);    /* one wave */
    put(w, 512, 10);
    put(w, 0, 1);    /* amplitudes coded directly */
    put(w, (uint32_t)amp, 6);
    put(w, 0, 5);    /* phase */
    tail(w);
}

/* spectral line `line` of subband 0 at +1, the rest 0: word length 6 with code table 0, whose
   book codes 0 as 010 and 1 as 1010 (then a sign bit) */
static void line_frame(bw *w, int sf, int line)
{
    head(w, 6, 0);
    put(w, 0, 2);    /* scale factors coded directly */
    put(w, (uint32_t)sf, 6);
    put(w, 1, 1);    /* full code table set */
    put(w, 0, 1);    /* table type 0 */
    put(w, 0, 2);    /* code tables coded directly */
    put(w, 0, 1);    /* for every unit */
    put(w, 0, 3);    /* table 0 */
    for (int i = 0; i < 16; i++) {
        if (i == line) { put(w, 0xA, 4); put(w, 0, 1); }
        else put(w, 2, 3);
    }
    middle(w);
    put(w, 0, 1);    /* no tones */
    tail(w);
}

/* power of x at f hertz (44.1 kHz) */
static double goertzel(const int16_t *x, int n, double f)
{
    double c = 2 * cos(2 * 3.14159265358979 * f / 44100), s1 = 0, s2 = 0;
    for (int i = 0; i < n; i++) {
        double s = x[i] + c * s1 - s2;
        s2 = s1;
        s1 = s;
    }
    return (s1 * s1 + s2 * s2 - c * s1 * s2) / n;
}

static void test_tone(void)
{
    static int16_t pcm[8][A3P_FRAME_SAMPLES];
    bw w = {{0}, 0};
    tone_frame(&w, 40);
    a3p_dec *d = a3p_create(1);
    CHECK(d != NULL);
    if (!d) return;
    for (int f = 0; f < 8; f++) CHECK(a3p_decode(d, w.b, 64, pcm[f]) == 0);
    /* index 512 of 2048 per sample of subband 0 (44100 / 16 Hz): 689 Hz */
    const int16_t *x = pcm[3];
    int n = 4 * A3P_FRAME_SAMPLES, peak = 0;
    double on = goertzel(x, n, 44100.0 / 64), off1 = goertzel(x, n, 300), off2 = goertzel(x, n, 1500), e = 0;
    for (int i = 0; i < n; i++) {
        e += (double)x[i] * x[i];
        if (abs(x[i]) > peak) peak = abs(x[i]);
    }
    CHECK(on > 100 * off1 && on > 100 * off2);
    CHECK(on > 0.4 * e / n);   /* a sine's power sits in its bin: half of the mean square */
    CHECK(fabs(peak - pow(2.0, (40 - 3) / 4.0)) < 10);   /* the level is 2^((index - 3) / 4) */
    double e3 = 0, e6 = 0;     /* steady from frame to frame */
    for (int i = 0; i < A3P_FRAME_SAMPLES; i++) {
        e3 += (double)pcm[3][i] * pcm[3][i];
        e6 += (double)pcm[6][i] * pcm[6][i];
    }
    CHECK(fabs(e3 - e6) < 0.01 * e3);
    a3p_destroy(d);
}

static void test_line(void)
{
    static int16_t pcm[8][A3P_FRAME_SAMPLES];
    bw w = {{0}, 0};
    line_frame(&w, 50, 8);
    a3p_dec *d = a3p_create(1);
    if (!d) { CHECK(d != NULL); return; }
    for (int f = 0; f < 8; f++) CHECK(a3p_decode(d, w.b, 64, pcm[f]) == 0);
    /* line 8 of subband 0's 128 (0-1378 Hz): about 90 Hz */
    const int16_t *x = pcm[3];
    int n = 4 * A3P_FRAME_SAMPLES;
    double low = 0, high = 0, e = 0;
    for (int f = 10; f <= 400; f += 10) low += goertzel(x, n, f);
    for (int f = 600; f <= 4000; f += 100) high += goertzel(x, n, f);
    for (int i = 0; i < n; i++) e += (double)x[i] * x[i];
    CHECK(e / n > 100.0);
    CHECK(low > 50 * high);
    a3p_destroy(d);
}

static void test_refused(void)
{
    static int16_t pcm[A3P_FRAME_SAMPLES * 2];
    a3p_dec *d = a3p_create(1);
    if (!d) { CHECK(d != NULL); return; }
    bw w = {{0}, 0};
    head(&w, 0, 1);  /* muted */
    middle(&w);
    put(&w, 0, 1);
    tail(&w);
    pcm[5] = 99;
    CHECK(a3p_decode(d, w.b, 16, pcm) == 0);
    int zero = 1;
    for (int i = 0; i < A3P_FRAME_SAMPLES; i++) zero &= pcm[i] == 0;
    CHECK(zero);
    uint8_t bad[16] = {0x80};    /* start bit set */
    CHECK(a3p_decode(d, bad, sizeof bad, pcm) == -1);
    uint8_t stereo[16] = {0x20}; /* a stereo unit in a mono stream */
    CHECK(a3p_decode(d, stereo, sizeof stereo, pcm) == -1);
    CHECK(a3p_create(3) == NULL);
    a3p_destroy(d);
}

int main(void)
{
    test_tone();
    test_line();
    test_refused();
    TEST_DONE();
}
