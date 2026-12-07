/* Fixes to the game's own code and tables, applied to the program in memory right after it loads
   (so the recompiled library is made from the fixed program). Each fix finds its place by content: the
   instructions around it must be exactly the expected ones, or it isn't applied. See DESIGN.md,
   "Game fixes". */
#ifndef RW_GAMES_FIXES_H
#define RW_GAMES_FIXES_H

#include "cpu/allegrex.h"

/* Applies every fix whose place is found in the module (addresses lo to hi). RW_NO_FIXES=1 (a
   development switch) applies none. Returns how many were applied. */
int fixes_apply(alg_cpu *c, uint32_t lo, uint32_t hi);

#endif
