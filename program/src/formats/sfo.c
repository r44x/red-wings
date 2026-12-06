#include "formats/sfo.h"

#include <string.h>

static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }

bool sfo_parse(sfo *out, const uint8_t *d, size_t n)
{
    uint32_t keys, data, count;
    memset(out, 0, sizeof *out);
    if (n < 20 || memcmp(d, "\0PSF", 4) != 0) return false;
    keys = le32(d + 8);
    data = le32(d + 12);
    count = le32(d + 16);
    if (count > SFO_MAX || 20 + (size_t)count * 16 > n || keys > n || data > n) return false;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *r = d + 20 + i * 16;
        sfo_entry *e = &out->e[out->count];
        size_t ko = (size_t)keys + le16(r), klen;
        uint16_t fmt = le16(r + 2);
        uint32_t len = le32(r + 4);
        size_t vo = (size_t)data + le32(r + 12);
        const uint8_t *z;
        if (ko >= n || vo > n || len > n - vo) return false;
        z = memchr(d + ko, 0, n - ko);
        if (!z) return false;
        klen = (size_t)(z - (d + ko));
        if (klen >= sizeof e->key) continue;
        memcpy(e->key, d + ko, klen);
        if (fmt == 0x0404) {                        /* u32 */
            if (len < 4) return false;
            e->is_int = true;
            e->num = le32(d + vo);
        } else {                                    /* 0x0204 UTF-8 text, 0x0004 raw */
            size_t sl = len < sizeof e->str ? len : sizeof e->str - 1;
            memcpy(e->str, d + vo, sl);
            e->str[sl] = 0;
        }
        out->count++;
    }
    return true;
}

static const sfo_entry *find(const sfo *s, const char *key)
{
    for (int i = 0; i < s->count; i++)
        if (strcmp(s->e[i].key, key) == 0) return &s->e[i];
    return NULL;
}

const char *sfo_str(const sfo *s, const char *key)
{
    const sfo_entry *e = find(s, key);
    return e && !e->is_int ? e->str : NULL;
}

bool sfo_int(const sfo *s, const char *key, uint32_t *out)
{
    const sfo_entry *e = find(s, key);
    if (!e || !e->is_int) return false;
    *out = e->num;
    return true;
}
