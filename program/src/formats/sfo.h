/* PARAM.SFO: the PSP's key/value table describing a game (DISC_ID, DISC_VERSION, TITLE ...).
   Layout in PCUP/knowledge/psp.md. */
#ifndef RW_FORMATS_SFO_H
#define RW_FORMATS_SFO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SFO_MAX 32

typedef struct {
    char key[32];
    bool is_int;
    uint32_t num;
    char str[128];      /* UTF-8, cut at 127 bytes */
} sfo_entry;

typedef struct {
    int count;
    sfo_entry e[SFO_MAX];
} sfo;

bool sfo_parse(sfo *out, const uint8_t *data, size_t n);
const char *sfo_str(const sfo *s, const char *key);           /* NULL if missing or a number */
bool sfo_int(const sfo *s, const char *key, uint32_t *out);

#endif
