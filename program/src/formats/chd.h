/* CHD v5 ("MComprHD", chdman's format) as a 2048-byte-sector image, so the ISO 9660 reader and
   everything above it work on it unchanged. Two kinds of PSP CHD exist:
   - DVD type (chdman createdvd): unit 2048 bytes, the ISO's bytes hunk after hunk; codecs zlib,
     lzma, zstd and flac (huff is reported as unsupported);
   - CD type (chdman createcd from an ISO or cue): unit 2448-byte frames; the first data track's
     2048-byte user data is the image; codecs cdlz, cdzl, cdzs, cdfl.
   Container and CD codec handling from SBPC's reader; the codecs from SBPC and Penguin-Explosion.
   Parent (diff) CHDs are refused. */
#ifndef RW_FORMATS_CHD_H
#define RW_FORMATS_CHD_H

#include "formats/storage.h"

/* The image inside a CHD file. file must outlive it. */
storage *chd_open_image(storage *file, char *err, size_t cap);

/* For identify: "DVD, codecs lzma zlib huff flac, 4096-byte hunks". */
void chd_describe(storage *image, char *out, size_t cap);

#endif
