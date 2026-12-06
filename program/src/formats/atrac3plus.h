/* ATRAC3plus decoder: Sony's codec for the PSP's music (sceAtrac3plus, RIFF WAVE files with codec
 * tag 0xFFFE and the ATRAC3plus GUID) and for the sound of PSMF movies. Each frame is a fixed
 * number of bytes (the RIFF block size, or (config & 0x3FF) + 1 times 8 from the 0x0FD0 frame
 * header in movies) and gives 2048 samples per channel. Mono and stereo; the format has no
 * public specification, so its structure and tables follow FFmpeg's decoder (see atrac3plus.c). */
#ifndef RW_FORMATS_ATRAC3PLUS_H
#define RW_FORMATS_ATRAC3PLUS_H

#include <stddef.h>
#include <stdint.h>

#define A3P_FRAME_SAMPLES 2048

typedef struct a3p_dec a3p_dec;

a3p_dec *a3p_create(int channels);     /* 1 or 2; NULL otherwise */
void a3p_destroy(a3p_dec *d);
void a3p_reset(a3p_dec *d);            /* forget the overlap, as at the start of a stream */

/* Decodes one frame into 2048 interleaved 16-bit samples per channel. Returns 0, or -1 when the
 * frame can't be decoded (the output is then silence and the next frame decodes as usual). */
int a3p_decode(a3p_dec *d, const uint8_t *frame, size_t len, int16_t *out);

#endif
