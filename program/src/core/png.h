/* A minimal PNG writer (RGBA, 8 bits, deflate "stored" blocks): screenshots for the deep test and
   boot reports. PNG and zlib layouts from their specifications (RFC 2083, RFC 1950/1951). */
#ifndef RW_CORE_PNG_H
#define RW_CORE_PNG_H

#include <stdbool.h>
#include <stdint.h>

bool png_write_rgba(const char *path, const uint8_t *rgba, int w, int h);

#endif
