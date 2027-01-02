/* A readable range of bytes: a file, a part of another storage, or (later) a decompressed or
   decrypted view. Every level of a dump is read through this, so formats stack without
   temporary files (the same idea as Penguin's storage). */
#ifndef RW_FORMATS_STORAGE_H
#define RW_FORMATS_STORAGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct storage storage;
struct storage {
    uint64_t size;
    bool (*read)(storage *s, uint64_t off, void *buf, size_t n);   /* the whole range or false */
    void (*close)(storage *s);
};

storage *storage_open_file(const char *path);
/* A window [off, off + size) of parent. The parent must outlive it. */
storage *storage_sub(storage *parent, uint64_t off, uint64_t size);
/* A copy of n bytes held in memory (tests, small decrypted files). */
storage *storage_memory(const void *data, size_t n);
/* The same bytes as parent, which it owns from now on, with what comes after the last read fetched
   ahead on a thread of its own (the game reads a scene in 192 KiB pieces a few vblanks apart, and
   waits for each: 7 ms to decompress from a CHD, 13 ms from a card that reads 15 MB/s). Safe from one reader at a time. NULL without memory, and
   parent is then still the caller's. */
storage *storage_ahead(storage *parent);

bool storage_read(storage *s, uint64_t off, void *buf, size_t n);   /* false past the end */
void storage_close(storage *s);                                     /* NULL is fine */

#endif
