/* PSMF, the PSP movie file: a "PSMF" header whose big-endian word at +8 is where an MPEG-2
 * program stream starts. Video is H.264 in PES stream 0xE0; audio (ATRAC3plus) is private stream
 * 0xBD. This splits the video into access units, each starting at an access unit delimiter, and
 * joins the audio: each 0xBD payload starts with 4 bytes (the substream, 0 here, then where the
 * packet's first frame header is), and the rest, across packets, is a run of frames, each an
 * 8-byte header (0F D0, a big-endian config word: bytes (config & 0x3FF) + 1 times 8,
 * channels (config >> 10) & 7, then 4 zeros) and the frame. Every movie of FFIV CC checks out
 * so: 744-byte stereo frames, the last ending at the end of the data. */
#ifndef RW_FORMATS_PSMF_H
#define RW_FORMATS_PSMF_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint8_t *es;         /* the video elementary stream */
    size_t es_len;
    size_t *au;          /* start offset of each access unit in es; au[n_au] = es_len */
    int n_au;
    int64_t first_pts;   /* 90 kHz, of the first video packet; -1 if none */
    int audio_packets;
    uint8_t *audio;      /* the ATRAC3plus frames with their headers, in order */
    size_t audio_len;
} psmf_video;

/* Demuxes a whole PSMF file. 0 on success, -1 if it isn't one or memory runs out. */
int psmf_demux(const uint8_t *file, size_t n, psmf_video *out);
void psmf_free(psmf_video *v);

#endif
