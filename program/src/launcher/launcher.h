/* Launcher entry points. */
#ifndef RW_LAUNCHER_LAUNCHER_H
#define RW_LAUNCHER_LAUNCHER_H

#include <stdbool.h>
#include <stddef.h>

/* The launcher window. Returns the process exit code. */
int launcher_gui(void);

/* Plays a version without the launcher (--play [id]): the provider's play. With no id, the newest
   version that is ready. Returns the exit code (3: no such version, or not recompiled). */
int launcher_play(const char *id);

/* --from-launcher: our launcher started the game, so its overlay offers Back to Launcher (a game
   started by RecompLauncher's --play doesn't). */
void launcher_set_from_launcher(bool on);
bool launcher_from_launcher(void);

/* argv here starts after "--cli". Returns the process exit code. */
int launcher_cli(int argc, char **argv);

/* main() hands over its --data / --portable options, so "Back to Launcher" and child processes
   (recompiling) can use the same data folder. */
void launcher_remember_args(bool portable, const char *data_dir);
/* The command line the program started with (NULL-terminated), to start it again (Restart). */
void launcher_remember_argv(int argc, char **argv);
const char *const *launcher_argv(void);
/* --from-launcher: the game was started by our launcher, so the overlay offers Back to Launcher. */
void launcher_set_from_launcher(bool on);
bool launcher_from_launcher(void);

/* Path of rw.ini in the data folder. */
const char *launcher_config_path(void);

/* The games folder: an override (--games), else the games_dir setting, else the repository's
   games/ (or <data>/games outside the repository layout). */
void launcher_games_dir(const char *override, char *out, size_t cap);

/* The dumps found in a folder: how many files look like a supported dump. Template: replace with
   the console's scan (identify each dump by content, never by file name). */
int launcher_scan(const char *games_dir, bool print);

/* rw --cli launcher-shot: a picture of the launcher without a window (launcher_shot.c). */
int launcher_shot(int argc, char **argv);

#endif
