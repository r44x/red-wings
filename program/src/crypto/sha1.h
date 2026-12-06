/* SHA-1 (FIPS 180-4). Used to recognise versions and verify dumps, as recorded hashes are SHA-1. */
#ifndef RW_CRYPTO_SHA1_H
#define RW_CRYPTO_SHA1_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t h[5];
    uint64_t len;          /* bytes hashed so far */
    uint8_t buf[64];
    size_t fill;
} sha1_ctx;

void sha1_init(sha1_ctx *c);
void sha1_update(sha1_ctx *c, const void *data, size_t n);
void sha1_final(sha1_ctx *c, uint8_t out[20]);
void sha1(const void *data, size_t n, uint8_t out[20]);

/* 40 lower-case hex digits and a terminator. */
void sha1_hex(const uint8_t digest[20], char out[41]);

#endif
