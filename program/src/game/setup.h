/* RecompLauncher's setup step (packaging/recomplauncher.json, "prepare"):
   rw --data <data> --cli prepare --setup [--game=<dump>] [--eboot=<EBOOT.BIN>] */
#ifndef RW_GAME_SETUP_H
#define RW_GAME_SETUP_H

#include <stdbool.h>

/* True when a "prepare" command line is the setup step (it has --setup). */
bool setup_wanted(int argc, char **argv);

/* Checks the picked files by content, copies them into the games folder (<games>/<title ID>/), recompiles
   that version and writes <data>/prepared.txt (its title ID) last. Prints "progress <0-1> <text>" lines,
   and "wrong-input <game|eboot> <reason>" for a picked file that is wrong. Without --game (RecompLauncher
   reruns it so once the player's copy is gone) it rebuilds from its own copy. 0 done, 1 failed. */
int setup_run(int argc, char **argv);

#endif
