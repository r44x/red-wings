/* The game window: the PSP run in real time, its picture, sound and buttons through SDL3, with the
   F1 / L3+R3 overlay over it. */
#ifndef RW_GAME_GAME_WINDOW_H
#define RW_GAME_GAME_WINDOW_H

#include <stdbool.h>

typedef struct {
    const char *title_id;     /* "ULUS10560" */
    const char *elf;          /* the user's decrypted EBOOT.BIN */
    const char *dump;         /* the disc (ISO, CHD or folder) */
    const char *stamp;        /* the version's prepared.ini: Reset recompilation removes it */
} game_args;

/* Returns the exit code: 0 the player quit, 1 the game could not start, 3 the game stopped (the
   reason is in the log and was shown to the player). */
int game_window_run(const game_args *a);

/* The launcher's provider (launcher_project.c, in a library without SDL) plays through this:
   main() hands it game_window_run. Without it, play fails (the launcher's tests). */
void launcher_project_set_runner(int (*run)(const game_args *a));

#endif
