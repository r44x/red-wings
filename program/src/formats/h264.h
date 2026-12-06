/* H.264 video decoder for the PSP's movies (PSMF): Main profile as the game's movies use it, written
 * from ITU-T Rec. H.264 (05/2003). Frames only (no fields or MBAFF), CABAC, I and P slices, 4:2:0,
 * 8 bits, one slice group, one reference frame. Pictures come out in decoding order, which is
 * display order for streams without B slices (the movies use pic_order_cnt_type 2). */
#ifndef RW_FORMATS_H264_H
#define RW_FORMATS_H264_H

#include <stddef.h>
#include <stdint.h>

typedef struct h264_dec h264_dec;

h264_dec *h264_create(void);
void h264_destroy(h264_dec *d);

/* Decodes the NAL units in data, an Annex B byte stream (start codes 00 00 01 or 00 00 00 01),
 * normally one access unit. Returns how many pictures were completed (0, 1 or more), or -1 when
 * the stream uses something this decoder doesn't (the log says what). */
int h264_decode(h264_dec *d, const uint8_t *data, size_t n);

/* Size of the last completed picture after cropping; 0 if there is none yet. */
int h264_picture_size(const h264_dec *d, int *w, int *h);

/* The last completed picture as RGBA (BT.601, studio range), out_stride bytes per row. */
void h264_to_rgba(const h264_dec *d, uint8_t *out, int out_stride);

/* Its planes: c 0 = Y, 1 = Cb, 2 = Cr (cropped origin), with their stride. NULL if none. */
const uint8_t *h264_plane(const h264_dec *d, int c, int *stride);

#endif
