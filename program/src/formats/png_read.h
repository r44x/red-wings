/* PNG decoding (RFC 2083), enough for a PSP's ICON0.PNG: 8 bits per sample, grey, RGB, palette,
   grey + alpha or RGBA, not interlaced. The launcher's picture of a version. */
#ifndef RW_FORMATS_PNG_READ_H
#define RW_FORMATS_PNG_READ_H

#include <stddef.h>
#include <stdint.h>

/* RGBA (malloc'd, w * h * 4 bytes), or NULL when the file is damaged or in a layout not handled. */
uint8_t *png_read_rgba(const uint8_t *data, size_t n, int *w, int *h);

#endif
