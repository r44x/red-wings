/* Deflate decompression (RFC 1951) and its zlib wrapper (RFC 1950), from Penguin-Explosion:
   CHD's "zlib" and "cdzl" codecs store raw Deflate. */
#ifndef RW_FORMATS_INFLATE_H
#define RW_FORMATS_INFLATE_H

#include <stddef.h>
#include <stdint.h>

/* Decompresses a raw deflate stream into dst. Returns the decompressed size, or -1 on damaged
   input or a size over cap. */
long inflate_raw(const uint8_t *src, size_t src_len, uint8_t *dst, size_t cap);

/* The same inside a zlib stream (header, deflate, Adler-32): -1 also when the checksum is wrong. */
long zlib_decompress(const uint8_t *src, size_t src_len, uint8_t *dst, size_t cap);

uint32_t adler32(const void *data, size_t len);

#endif
