/* A folder holding a disc's files (UMD_DATA.BIN, PSP_GAME/...), as a decryption tool writes
   it next to the decrypted EBOOT.BIN, read as if it were the disc: an ISO 9660 image made up on
   the fly. The volume descriptors and directories are built in memory; each file's sectors come
   from the file itself. Everything that reads an ISO (verify, extract, the game's file access)
   then works unchanged.

   Games may read raw sectors (disc0:/sce_lbn...) at positions found through the file system, so
   when the version is known each file is put at the sector it has on the real disc (the
   version's manifest records them); the made-up image then matches the disc's layout. */
#ifndef RW_FORMATS_DISC_FOLDER_H
#define RW_FORMATS_DISC_FOLDER_H

#include "formats/storage.h"
#include "games/versions.h"

#include <stddef.h>

/* True if dir holds PSP_GAME/PARAM.SFO (names in any case). */
bool disc_folder_sniff(const char *dir);

/* The made-up image. layout: the version's files with their sectors (NULL, or one that doesn't
   fit the folder, lays the files out one after another). Files that aren't part of a disc are
   left out: ELF files other than PSP_GAME/SYSDIR/EBOOT.BIN (the user's decrypted copy) and
   names starting with a dot. */
storage *disc_folder_open(const char *dir, const rw_file_hash *layout, int nlayout, char *err, size_t cap);

#endif
