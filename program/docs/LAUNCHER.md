# The launcher

The launcher is the window that opens first. The player picks a game and its version, recompiles it once, and plays. Its look comes from the Penpot file "PCUP Overlay", from the boards whose names start with "Launcher /". The user agreed on its behaviour on 2026-12-06. Every project uses this launcher (PCUP rule). A project plugs in only what is particular to its console:

- what versions exist and what state each one is in;
- how a version is recompiled;
- how a version is played.

The template provides everything else: the look, the cartridges, navigation, the Version dropdown, the options, progress and the quit confirmation. The F1 overlay is not part of it: it opens only in the game window (the user, 2026-12-09), and in the launcher F1 and L3+R3 do nothing.

## The boards

| Board | Shows |
|---|---|
| Launcher / Switch icon square / Keyboard | square pictures; the first cartridge is selected and focused; a second one is Not recompiled |
| … / Play focused | the same, with the focus on Play (the cartridge stays selected) |
| Launcher / PSP icon 144x80 / Keyboard | wide pictures (a PSP `ICON0.PNG` is 144 × 80) |
| Launcher / Saturn title-screen 4:3 / Keyboard | a title-screen frame captured during prepare, and the drawn tile of a version not recompiled yet |
| Launcher / Recompiling | a version being recompiled, with its progress bar |
| Launcher / Nothing found / Keyboard | no version found: the generic cartridge (the drawn tile, Accepted regions and formats wrapped, no pill), its details and Open games folder |

`rw --cli launcher-shot --demo <switch|psp|saturn|recompiling>` draws the same screens from made-up versions, so you can compare the code with the boards. Add `--focus 0:0` for Play focused.

## Layout

- **Window:** 850 × 594 at 100%. It is larger on a display that scales, and never smaller than that.
  - Resizing stretches it to the width: the shelf grows, the details card fills the width, and any spare height goes above the footer.
  - F11 switches between full screen and a window. This uses the overlay's Window mode row (the row with `"builtin": "window_mode"`, found by `ov_def_window_mode`), so the launcher and the game share it. Its first choice is the window and its last is full screen, whatever its key and values: the template's `video_window` (`windowed` / `borderless`), or `video_fullscreen` (`0` / `1`) in SBPC and Penguin Explosion.
- **Header:** the overlay's header without its game status.
  - The initials tile.
  - The game line (`header.game`) and the project title (`header.title`).
  - The close button, in full screen only (the user, 2026-12-06): in a window the system's own close button does it. It works with the mouse only and asks before quitting, as Esc does. On the boards it is hidden ("Close Button (full screen only)"), since they show a window.
  - The window title is the project title: "Red Wings", without the dash in its folder name.
- **Shelf:** one cartridge per release found, left aligned and scrolling sideways when there are many. A version not found has no cartridge: most players have one version (the user, 2026-12-06).
  - **Faded ends** (the user, 2026-12-06): where cartridges go on past an end of the shelf, that end fades to transparent over 56 px instead of cutting them. The background under the end is kept before the cards are drawn and mixed back in after (smoothstep), so it fades into the window's own gradient. The selected cartridge scrolls clear of a faded end.
  - **While the first scan runs:** "Looking for games…", then what the scan checks now (the provider's progress, such as "Checking Saturn Bomberman (Europe).chd (3 of 10)") and a thin blue bar, 360 wide (the user, 2026-12-06: the first scan of a folder of CHDs took long with no sign of progress).
  - Each card has the picture, then `Version:`, `Format:` and `Region:` lines.
  - A muted "Untested" line follows for versions nobody has played through.
  - Then come the status pill, a divider across the whole card, and the game's name.
  - The selected cartridge has a dark purple tint. The focus is a ring 4 px outside the element.
- **The generic cartridge** (the user, 2026-12-06), when no version is found:
  - one cartridge for the game: the drawn tile with its full title (`launcher.title`, else `header.game`) and the console;
  - `Accepted regions:` and `Accepted formats:` lines, gathered from every version's regions and formats. Each wraps at spaces in a column 150 wide and is never cut (the user, 2026-12-06);
  - no version, no region, no status pill.

  Its details show the title alone, then the facts Accepted regions and Accepted formats (every version's, each named once), "Put your dump of <title> in the games folder.", and **Open games folder**. It is replaced by the found versions' cartridges at the next scan.
- **Pictures:** each fits in a box at most 180 wide and 116 tall, keeping its shape:
  - square: 116 × 116;
  - a 144 × 80 PSP icon: 180 × 100;
  - 4:3: 155 × 116.

  With no picture, the card shows a drawn tile: a quiet purple tile with the game's name and the console's name (`launcher.console`), centred.
  - The game's name wraps at spaces onto up to three lines; the third is cut with an ellipsis if it's still too long.
  - The console's name wraps onto as many lines as it needs and is never cut (the user, 2026-12-06: "NINTENDO SWITCH" was cut on the 4:3 tile).
- **Details card:**
  - the game's name and region, with the status pill on the right;
  - the facts (`launcher.facts`);
  - the status line. While recompiling, a thin progress bar sits under it;
  - the actions.
- **Footer:** the hints Move (← →), the main action (Enter / A), Fullscreen (F11, keyboard only) and Quit (Esc / B).

## States and actions

| State | Pill | Actions |
|---|---|---|
| Ready | green #4ADE80 | **Play**, Version (when there are several versions), the project's options (`launcher.actions`), the project's own button |
| Not recompiled | amber #F5C542 | **Recompile**, Version, the project's own button |
| Recompiling | blue #60A5FA, with progress | **Recompiling…** (disabled) |
| Can't recompile | red #F87171 | **Open games folder**, Version. The status line says what is missing. |
| Not found | none | No cartridge of its own. When nothing is found: the generic cartridge, with **Open games folder** |

- **Add-ons** (`lv_entry.addon`, 2026-12-06, SBPC's demo disc): a disc the project imports content from for its games, not a game. Its cartridge comes after the games, with the same look and an import's words: **Not imported** (amber) with **Import**, which runs prepare; **Importing…** (blue, with progress); **Imported** (green) with no button; **Can't import** (red) with Open games folder. No Play, Version, options or project button; Native code reads "None". `about` is its status line (what it adds, where it stands). With only add-ons found, the generic cartridge comes first. The Saturn demo (`--demo saturn`) has one.
- **Untested versions:** the status line starts with "This version hasn't been tested and may not work."
- **One job at a time:** while one version recompiles, Play and Recompile wait.
- **Failed recompilation:** the version's status line says so and points to `logs/prepare.log`.

## Controls

- **Moving around:**
  - ← → move between cartridges. ↓ goes to the actions, where ← → move between buttons, and ↑ goes back to the shelf.
  - Enter or A runs the focused action. On a cartridge, it runs that cartridge's main action (Play, Recompile, Open games folder).
- **Dropdowns:** ↑ ↓ pick a value, Enter keeps it, Esc closes the list.
  - A segmented option in the action row moves to its next value with Enter.
- **Quitting:** Esc or B asks "Quit <project>?" with Cancel focused, as the overlay's confirmations do. So do the close button and closing the window.
  - While a version recompiles, the dialog says that the recompilation goes on.
- **Mouse:** clicks work everywhere, and the wheel scrolls the shelf.
  - **Hover** (the user, 2026-12-06): what is under the mouse gets a brighter background, never the ring: buttons, dropdowns, the dialog's buttons, the close button and the cartridges. The focus moves only with a click or a key, as in the overlay.
  - **The focus ring shows only after a key or a pad** (the user, 2026-12-06). A click moves the focus without a ring, and hides the ring until the next key or pad press; that first arrow press only shows where the focus is, without moving it. So a confirmation opened by a click (the close button, the window's own) has no ring. The overlay does the same. At start the ring is on the selected cartridge, as on the boards.
- **Gamepad:** D-pad or left stick, A, B.
- **No overlay here** (the user, 2026-12-09): F1 and L3+R3 do nothing in the launcher (`launcher_gui.c` drops them before the overlay host sees them); the overlay opens only in the game window. Esc never opens it anywhere.

## Versions and cartridges

- **Release key:** each version carries one (`lv_entry.release`). Versions with the same key share one cartridge.
- **Version shown:** the newest (`order`), or the one the player last picked, saved as `launcher_pick_<release>` in the ini.
- **Selection:** the selected cartridge is saved as `launcher_selected`.
- **Saves:** when a newer version of a release appears, the project copies the saves forward itself, in prepare.

## What a project writes

### `program/overlay.json`, the `launcher` section

```json
"launcher": {
  "console": "Sony PSP",
  "facts": ["product_code", "format", "version", "native_code"],
  "actions": ["language"]
}
```

- `console`: the console's name, shown on the drawn tiles.
- `title`: the game's full title on the generic cartridge, when `header.game` is styled otherwise (SBPC's is "SATURN BOMBERMAN"). Optional; the default is `header.game`.
- `facts`: up to 6 of `product_code`, `format`, `version`, `region` and `native_code`. The default is the four above.
- `actions`: up to 4 overlay rows shown next to Play, by id. Only dropdown or segmented rows with choices of their own qualify, so their values are the overlay's settings, with the same ini keys. The build fails on anything else.

### `src/launcher/launcher_project.c`, the provider

`launcher_provider` (`launcher_provider.h`) has these members:

- `scan(games_dir, progress, ctx)`: every supported version, found or not, with its state. It runs on a worker thread.
  - **Progress:** `progress(ctx, 0..1, what)` (may be NULL) says what it checks now, in plain words, as prepare's does. Report per file when identifying a file is slow (hashing a whole disc); coarse steps are enough otherwise.
  - **Recognition:** by content (hashes, IDs), never by file name.
  - **State:**
    - Ready when its stamp is there;
    - Not recompiled when its dump is found;
    - Can't recompile when keys or an update are missing (`problem` says which);
    - an add-on (`addon`, with `about`): Not recompiled until imported, Ready once it is (shown as Not imported and Imported);
    - otherwise Not found. These get no cartridge, but their regions and formats (written as a ", " list, "XCI, NSP") make the generic cartridge's Accepted regions and formats, so list every supported version.
  - **Product code:** from the dump, when the format holds it, or else from the project's table (PCUP rule).
  - **Picture:** `launcher_picture_path(id)`.
- `prepare(entry, progress)`: runs in the child process `rw --cli prepare <id> --status <file>`.
  - It copies and recompiles, calling `progress(0..1, "what")` as it goes. The launcher shows that on the bar.
  - It saves the picture with `launcher_save_picture` and writes the stamp last.
  - Making the picture, the template's way: the console's own icon converted to RGBA, or a frame of the game run headless for a few frames with scripted input. If the picture fails, prepare doesn't: the launcher draws its tile.
- `play(entry)`: the game window, for `rw --play <id>`.
- Optional:
  - `extra_label` / `extra_action`: a button of the project's own. `extra_action` returning true has the launcher recompile that version, with its progress bar (Penguin Explosion's "Recompile" when play found code the last recompilation missed).
  - `picture`: a picture that isn't a file.

The template's provider lists one made-up version that is never found. `launcher_demo.c` holds the demo provider.

### The cached picture

The picture is a 32-bit BMP at `<built dir>/<version id>/picture.bmp`. `ui_image.h` writes it to `.tmp` first, then renames it, so a half-written file is never read. The template has no decoder for any other format: a project converts its console's picture itself (PCUP: no added libraries).

## How the window works

`launcher_gui.c`. The UI thread never waits:

- **Scan:** the provider's scan runs on a worker thread at start, after a recompilation, and when the window comes back to the front (dumps may have been added).
- **Recompile:** the child process `<self> [options] --cli prepare <id> --status <file>`, waited for by a worker thread. Its progress comes through the status file, a line `0.42<TAB>Compiling module 3 of 8`. Its output goes to `logs/prepare.log`.
  - If the launcher quits meanwhile, the child keeps going, and its stamp is still written last.
- **Play:** starts `<self> [options] --play <id> --from-launcher` on its own, then the launcher closes. The overlay's "Back to launcher" starts the launcher again. `--from-launcher` (`launcher_from_launcher()`) lets the game tell this apart from a `--play` started by RecompLauncher or a shortcut, which has no launcher to go back to.
- **Options:** both children get the options the launcher was started with: its `--data` (`paths_data_arg()`), or `--portable`, or nothing. Never `--data <paths_data_dir()>`: in the repository layout the built games sit in `recompiled/` itself, and with `--data` they would be looked for in `recompiled/generated`, so the game found no recompiled copy and quit (SBPC, 2026-12-06). `RECOMPLAUNCHER_DATA` reaches them through the environment.
- **The window:** `win_open_canvas` (`platform/window.h`) opens the launcher's window with an SDL renderer, before any game is set up. In the template it is `win_open`; a project whose game window is drawn some other way (its own GL, a render thread) gives the launcher this one instead, as SBPC and Penguin Explosion do.

`launcher_ui.c` (state and navigation) and `launcher_draw.c` (layout and drawing) use no SDL. `tests/test_launcher.c` covers them without a window.

## Command line

```sh
rw --cli launcher-list [games folder]   # the versions and their state, as the launcher shows them
rw --cli prepare [id] [--status f]      # recompile one version, or every one found and not recompiled
rw --play [id]                          # play the newest recompiled version, or that one
rw --cli launcher-shot --demo psp --out x.png [--size 1280x720 --scale 1.5 --focus 0:1 --open --quit|--quit-click --mouse 450,190 --fullscreen --prompts xbox]
rw --cli launcher-shot --scanning "Checking Game (USA).chd (3 of 10)" --out x.png   # the first scan under way
```

These development switches start with `RW_`:

- `RW_LAUNCHER_DEMO=<name>` opens the launcher with the demo's versions. Their Recompile pretends, slowly, and leaves a `demo.stamp`.
- `RW_LAUNCHER_SHOT=<file.bmp>` saves the window's first frame and quits.
