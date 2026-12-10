/* The fonts drawn in place of the game's own at 2x (sharp text, the video_game_font option): Zen Kaku Gothic New
   Bold, baked into libs/fonts/game_fonts.h. The rasteriser (gpu/raster.c) can't reach the UI's
   outline filler (rw_ui links rw_core, not the other way), so the game window and the command line
   hand it this font (psp_set_game_font). */
#ifndef RW_GAME_FONT_H
#define RW_GAME_FONT_H

#include "gpu/raster.h"

const raster_font *game_font(void);

#endif
