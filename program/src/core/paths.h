/* Where Red-Wings keeps config, logs, saves and cached modules. */
#ifndef RW_CORE_PATHS_H
#define RW_CORE_PATHS_H

#include <stdbool.h>

/* Where the data folder is, first match wins:
 * - a given data folder (--data <path>, else RECOMPLAUNCHER_DATA, set by RecompLauncher): that folder,
 *   with the built games in <data>/generated;
 * - portable mode (forced, or portable.txt next to the executable): <exe dir>/data;
 * - the repository layout (the executable in Red-Wings/builds, with libs/ and games/ beside it):
 *   Red-Wings/recompiled, which then also holds the built games directly;
 * - otherwise %APPDATA%\Red-Wings on Windows, $XDG_DATA_HOME/rw or ~/.local/share/rw on Linux. */
bool paths_init(bool force_portable, const char *data_dir);   /* data_dir: --data, or NULL */
bool paths_is_portable(void);
const char *paths_data_dir(void);
/* The --data folder given on the command line, or NULL. A process the program starts gets it again rather
 * than paths_data_dir(): in the repository layout, --data would move the built games to <data>/generated. */
const char *paths_data_arg(void);
const char *paths_log_dir(void);
/* Where Build & Play puts each version's recompiled game (<dir>/<version id>/...):
 * the data folder itself in the repository layout, <data>/generated otherwise. */
const char *paths_built_dir(void);
/* The repository's games folder (Red-Wings/games), or NULL outside the repository layout. */
const char *paths_games_dir(void);

#endif
