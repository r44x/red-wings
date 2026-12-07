# The in-game overlay

The overlay is the menu that opens over the game with **F1**, or **L3+R3** on a gamepad. Esc never opens it, because Steam Input maps B to Esc. Its look comes from the Penpot file "PCUP Overlay", and its behaviour was agreed with the user on 2026-12-05. Each project describes its own overlay in one JSON file. The template draws it, handles input, saves the values to the ini and generates the `settings` block of `recomplauncher.json` from the same file.

## The definition: `program/overlay.json`

`overlay.json` is the only source of the overlay's content. It is embedded in the executable at build time, so a JSON with errors fails the build rather than the player's run. CMake writes the `settings` block of `program/packaging/recomplauncher.json` from it, and a test fails when the committed manifest is out of date. That way every release package ships a correct manifest. Values are saved in the program's ini under each row's `ini` key.

- **Header:**
  - `initials` (2 or 3 letters on the accent tile)
  - `game` (the small spaced line, such as "PRINNY 1•2: EXPLODED AND RELOADED")
  - `title` (the recomp project, such as "Penguin Explosion")
  - `pauses`: true shows "Game is paused" and pauses the game while the overlay is open; false shows "Game is playing".
- **Tabs:** Video, Audio, Controls, Game, Saves, Recompilation and System, in that order. The project can adjust every row, built-in ones included, since a recompilation may support some of them or none. A tab with no rows is hidden.
- **Row types:**
  - `segmented`: Windowed / Borderless, 1× to 4×.
  - `dropdown`: Resolution, Language.
  - `slider`: volumes, with a % read-out.
  - `binding`: a keyboard cell and a controller cell for each action.
  - `action`: a button such as Open, Export, Reset, Restart or Quit.
  - `info`: the saves line, version and credits, the disclaimer.
- **Row fields:** `id`, `label`, `sub` (the grey second line), `ini`, `default`, `live`, the choices (`{label, value}`), `visible_if` (the row shows only while another setting has a given value), and `launcher: false` (the row stays out of `recomplauncher.json`).
- **Lists filled at runtime:** a dropdown can say `"source": "display_modes" | "refresh_rates" | "input_devices"`, and an info line can say `"source": "save_stats"`. The host reads the save folder for that line once each time the overlay opens, then again after an import or export, or when the window gets focus back (from the opened save folder). It doesn't read it again on every redraw. A project adds its own sources, and action handlers, in C. A row whose action has no handler is hidden.
- **Launcher:** the `launcher` section names the console, the facts the launcher's details show and the overlay rows offered next to Play, with the same settings. See [LAUNCHER.md](LAUNCHER.md).
- **Players:**
  - `max_players`
  - `per_player_prompts`: whether players 2 and up can have their own button prompts.

## Behaviour

- **Live rows** take effect at once (volumes, invert camera).
- **Other changes stay pending:**
  - They stay pending across tabs, and an accent dot marks a tab that has pending changes.
  - **Apply** applies every pending change, and is disabled when nothing is pending.
  - Closing with pending changes asks "Discard changes?".
- **Reset to defaults** resets the current tab, and on Controls only the current player. It always asks first.
- **Confirmations** all use one dialog: a title, a body, and Cancel and a confirm button, with no key hints.
  - Cancel has focus when the dialog opens. Esc or B always cancels, and only Enter or A on the confirm button confirms.
  - Focus is a lighter ring 2 px outside the button, as on the player chips. Like every focus ring, it shows only after a key or a pad (see Hover below). A purple confirm button uses the darker accent of the chosen chip (`OVC_ACCENT_DEEP`, #2B2170) with white text; a dangerous one stays red (the user's choice, 2026-12-06). The Penpot boards show both: Quit (Cancel focused) and Restart (Restart game focused).
  - The dialog is used for Quit, Restart, Back to Launcher, Reset to defaults, Reset recompilation, Remove player, Discard changes, Import saves, and a binding that is already used elsewhere.
- **Dropdowns:**
  - Enter or A opens a list of up to 6 items inside the panel, or a centred sheet in compact mode.
  - In the open list, Up and Down move, Enter or A picks, and Esc or B closes it without changing anything.
  - Left and Right on a closed dropdown step through the values.
- **Navigation:**
  - Rows don't wrap, and the list scrolls to keep the focused row visible, with a fade at the bottom.
  - Tabs wrap with Q/E or L1/R1.
  - Focus returns to the tab and row last used in this session, or the first row of Video on the first open.
  - F1, L3+R3 and Esc/B close the overlay, and closing checks for pending changes first.
  - Up from the first row of Controls moves to the player chips, where Left and Right change player.
  - The mouse works everywhere: click tabs and rows, drag sliders, scroll the list.
  - **Hover** (the user, 2026-12-06): what is under the mouse gets a brighter background, never the ring. A row gets the focused row's background without its border, and a button or the close button gets lighter. The focus moves only with a click or a key.
  - **The focus ring shows only after a key or a pad** (the user, 2026-12-06). A click moves the focus without a ring, and hides the ring until the next key or pad press; that first arrow press only shows where the focus is, without moving it. A dialog opened by a click therefore has no ring either.
- **Rebinding:**
  - Selecting a cell starts a 5-second countdown, shown as the cell's background draining away. Waiting it out is the only way to cancel.
  - Keys, gamepad buttons and mouse buttons (left, right, middle, X1, X2; not the wheel) can be bound. The click that starts a rebind is never taken as the binding.
  - If the input is already bound, a dialog says it is already used for "XYZ". Confirming moves it here and clears it there, and the other action shows "—" until it is bound again.
- **Players:**
  - The chips show each player's color, plus "+ Add player" up to `max_players`. There is no chip strip when the maximum is 1.
  - The player shown is a filled chip in a darker accent (`OVC_ACCENT_DEEP`, #2B2170) with white text, and has no outline. Focus is a lighter ring 2 px outside whichever chip has it (the user's choice, 2026-12-05). The Penpot boards match (updated 2026-12-05).
  - `overlay_goto` (and `--focus` in screenshots) takes `player_chips` or `add_player` to focus the strip.
  - Players 2 and up have a "Remove player" row, which asks first.
  - A player's device can be any connected pad, Keyboard or None; Player 1 also has Keyboard and controller (`auto`), which is the default. A new player starts with None. Choosing another player's device swaps the two players' devices, except that Player 1 is never left with None (it gets `auto`) and no other player gets `auto` (it gets None).
  - The number of players and each player's device are saved in the ini, with pads saved by GUID.
  - Without `per_player_prompts`, Button prompts is greyed for players 2 and up and shows "Same as Player 1".
- **System tab:**
  - The rows are Resume, Restart, Back to Launcher and Quit.
  - Back to Launcher shows only when the game was started from our launcher, not with `--play` or from RecompLauncher.
  - By default, Restart and Back to Launcher relaunch the program. A project can replace them, for example with an in-process reset.
- **Saves:**
  - The save locations are the same list as RecompLauncher's `saves`.
  - Export and Import use SDL3's native file dialogs and an uncompressed `.zip`.
  - Import asks first and copies the current saves to `saves.bak-<date>` before replacing them.
  - A project whose older versions exported saves another way gives the `import_dir` hook: the dialog then also offers any file, and the hook names the folder of saves that file belongs to (Penguin Explosion's 0.1 folder exports).

## Look

- **Tabs** are as wide as their label in the bold (600) weight, with the label centred, so selecting a tab never moves the others (the user's choice, 2026-12-06; the Penpot tabs have fixed label widths to match).
- **Drawing** is on the software canvas (`ui_canvas`) at the window's real pixel size, with clipping and scroll regions.
- **No glow anywhere** (the user's choice, 2026-12-05): behind the panel there is only a plain dim over the whole window (#07090D at 62%). Dropdown lists and confirmation dialogs are set apart by a lighter 1 px border (white at 16%) instead of a shadow.
- **Memory and speed** (`ovh_present`): the GPU puts the frame together, so the CPU only ever draws the panel itself.
  - The game's picture is scaled by the GPU, and the dim is a filled rectangle. Neither costs a window-sized buffer.
  - The panel is a layer of its own size (1.9 MB at 1080p), drawn and uploaded again only when something changed.
  - Closing the overlay frees the layer and the glyph and prompt caches, so a closed overlay holds about 220 KB.
  - Measured with `rw-overlay-demo --bench 300 --size 1920x1080` (2026-12-05): 0.2 ms a frame while open and still, 3.5–4 ms when it's drawn again every frame. Before these passes it took 26–54 ms and 52–100 ms.
- **Size:** the panel is 850×595 (1.43:1) at 1080p and grows with window height / 1080. It never shrinks below that.
  - With a 5% gap on each side, a window smaller than about 945×661 switches to **compact** mode: full window and no rounded border.
  - Compact mode (the PSP 480×272 boards) keeps only the Select and Close hints, puts L1/R1 icons on the tab bar, and scrolls the tab bar to keep the current tab visible.
- **Fonts:** Space Grotesk (title), Inter Tight (text) and JetBrains Mono (keycaps, numbers). All three are under the SIL OFL, and their credits go in the Recompilation tab. Built with `-DRW_UI_JAPANESE=ON` (a game whose messages can be Japanese), characters they lack come from Noto Sans JP 500 (`libs/fonts/ui_fonts_jp.h`, JIS X 0208, SIL OFL; credit it too), and wrapped text also breaks between Japanese characters, never before a closing mark or small kana.
- **Button prompts:** Kenney Input Prompts 1.5 (CC0). `program/scripts/icons_to_c.py` turns the SVG outlines of the icons in use into `libs/kenney/prompts.h`, drawn at any size in two colours (the shape, and the highlighted part such as a D-pad's pressed side, in the accent). The families are Keyboard & Mouse, Xbox, PlayStation, Switch and Steam Deck.
  - The family comes from the SDL gamepad type, and unknown pads use Xbox. The Button prompts setting is Auto or a forced family.
  - Prompts follow the last device actually used. The mouse counts after a click or about 8 px of movement.
  - Bound keys show as text keycaps (`Space`, `Shift`).

## Proof

- **Unit tests** with no game data. They cover:
  - a schema error
  - defaults
  - live rows and pending changes
  - rebinding conflicts
  - player limits
  - that the generated manifest matches the committed one
- `--cli overlay-shot --size WxH --tab <tab> --device <family>` saves PNGs of the overlay.
- **The demo:** `program/tests/overlay_demo.json` uses the design boards' exact texts. It is a test fixture only, and a new project's `overlay.json` starts as a neutral skeleton.
  - `overlay_demo.bat` builds and starts a magenta test window where F1 opens the overlay.

## Using it in a project

The code (see `src/ui/` and `src/platform/`):

| File | What it does |
|---|---|
| `ui/overlay_def.c` | reads `overlay.json` and the built-in rows (`"builtin": "window_mode"`, then any field overrides it) |
| `ui/overlay.c` | the state: values (live, pending, committed), navigation, players, dropdowns, confirmations, rebinding |
| `ui/overlay_draw.c` | the layouts, measured from the Penpot boards: full (850 x 594, scaled with height / 1080) and compact |
| `ui/ui_canvas.c`, `ui_text.c`, `ui_prompts.c` | the software canvas, the three fonts (`libs/fonts/ui_fonts.h`) and the prompts (`libs/kenney/prompts.h`) |
| `platform/overlay_host.c` | SDL3: F1 / L3+R3, keys, pads, sticks and mouse to navigation, the device used last, the runtime lists, the default actions, saving the ini |
| `ui/choice_page.c` | a page of choices over the game (see below) |
| `platform/overlay_shot.c` | screenshots without a window |
| `tools/ovtool.c` | `rw-ovtool`: checks and embeds `overlay.json`, writes the manifest's `settings`, and draws the program's icon (`icon <overlay.json> <out.png> [size]`: the header's tile with the initials, for the AppImage) |

In the program, the game loop calls `ovh_init` once with the embedded definition (`rw_overlay_json`, from `rw_embed_overlay()` in CMake), the ini, the save folder, the build stamp and the relaunch command lines, then each frame `win_pump()` (with `win_set_event_hook(ovh_event)`), `ovh_tick()` and `ovh_present(frame, w, h, smooth)`. While `ovh_is_open()` the game reads no input, and with `pauses` it stops too. `launcher_gui.c` is the working example.

A program that draws its frames itself (OpenGL, Vulkan) calls `ovh_compose(pw, ph, &layer)` instead of `ovh_present`: it returns the dim colour and the panel as an RGBA layer at its place in the window (`changed` says when to upload it again), and the program draws a full-window quad of the dim and the layer 1:1 over its own frame, restoring its GL state after. Penguin Explosion's `renderer_set_overlay_layer` is the working example. `platform/overlay_present.c` (the SDL renderer path) is then left out of the build.

A project's own rows need nothing in C unless they use a runtime list, a text or an action of its own: `ovh_project` has hooks for those (`list`, `text`, `has_action`, `action`) and `apply`, called whenever a setting takes effect (at once for live rows, on Apply for the others). Two more are optional:

- `pad_family`: the prompts to show for a controller of a given family. A game with its own button-picture setting (Penguin Explosion's Button style) returns that family, so the overlay's glyphs match the game's from the start.
- `import_dir`: see Saves above.

A dropdown with a `source` falls back to its own `choices` when the host's list is empty, so the manifest still offers them to RecompLauncher.

Row types: `toggle`, `segmented`, `dropdown`, `slider`, `binding`, `action`, `info`, `separator` and `text` (a typed value such as a player name: `max` characters, 32 by default and at most 95, `"ascii": true` to keep it to ASCII). A text row is in-game only: the manifest leaves it out. While it is typed into, Enter keeps the text, Esc drops it, and an emptied text goes back to the default.

Keys in the ini:

- a row's `ini` key; a per-player row (the Controls tab) is `p<N>_<ini>`, from `p1_`;
- bindings `p<N>_key_<id>` (SDL key names, a stick as four, `W,S,A,D`) and `p<N>_pad_<id>` (`south`, `lb`, `stick_l` ...); an unbound action is empty;
- `players`, `p<N>_device` (`auto`, `keyboard`, `none` or `pad:<SDL GUID>`) and `p<N>_prompts` (`auto` or a family).

The game window applies the bindings itself, each time the overlay closes: `input_configure_names` (`platform/input.h`) with the `p1_key_<id>` values, and `input_configure_pad` with the `p1_pad_<id>` names (a stick or trigger counts as pressed past half its travel; NULL goes back to the pad's buttons by position). `input_set_device` takes the `p1_device` value: the keyboard and every controller (`auto`), the keyboard alone, one controller (`pad:<GUID>`) or none; F1 and L3+R3 open the overlay whatever it is. Red Wings' `game/game_window.c` (`configure_input`) is the example.

Built-in rows: `window_mode`, `resolution`, `frame_rate`, `vsync`, `picture_shape`, `master_volume`, `input_device`, `button_prompts`, `open_saves`, `save_stats`, `separator`, `export_saves`, `import_saves`, `reset_recompilation`, `about`, `resume`, `restart`, `back_to_launcher`, `quit`. `"visible_if": null` drops a built-in row's condition. The host applies `window_mode`, `vsync`, `picture_shape` (`video_aspect`: `fit` keeps the game's shape, `fill` stretches it to the window, `win_set_stretch`) and `master_volume` itself; a project's own `apply` hook gets every key too.

## Pages of choices over the game

For the game's own questions (a console's message dialog, a list of save slots), `ui/choice_page.c` draws a page in the overlay's look, made from Penguin Explosion's save-data screen: the header ("<title> / <heading>"), the message, a card per choice and the footer's prompts. Its height follows what it holds (at most the overlay's 594). A `choice_list` gives the heading, the message, up to 32 choices (a title and an optional second line), `numbered` (slot cards with their number tile; without it, plain buttons), `first` (the choice focused) and `back` (what Back and the close button answer; `CHOICE_CLOSED` for none).

The program calls `ovh_page_show(&list)`, then `ovh_page_answer()` each frame: `CHOICE_NONE` while the player chooses, then the choice's index (the page closes itself). `ovh_page_hide()` takes it away unanswered, `ovh_page_shown()` says whether it is up. While it is shown (and the overlay closed) it has the keyboard (arrows, Enter or Space, Esc or Backspace), the pads (D-pad and left stick, South, East) and the mouse, and the game should get no input; F1 and L3+R3 still open the overlay over it. `ovh_present` and `ovh_compose` draw it like the overlay. `ui_text_covers(font, text)` says whether the fonts can draw a text (they have no Japanese), so a program can fall back when they can't. Red Wings' `message_page` (`game/game_window.c`) is the example.

## Seeing it

- `overlay_demo.bat` (in the project folder) builds `rw-overlay-demo` and opens its magenta window: F1 or L3+R3 opens the overlay with the boards' settings. Make the window small for the compact layout. Its settings and demo saves stay in `overlay-demo/` next to the program, in the build folder.
- `rw-overlay-demo --bench <frames> [--size WxH]` times frames with V-Sync off: closed, open and still, open and drawn every frame, and closed again. After each phase it prints what the overlay holds in memory.
- `rw-cli --cli overlay-shot --out shot.png [--size WxH] [--tab saves] [--device playstation] [--players 3 --player 2] [--focus <row>] [--confirm <row>] [--dropdown <row>] [--rebind <row>:<0|1>] [--set key=value]` draws one state as a PNG; `rw-overlay-demo --shot ...` does the same with the boards' settings. With `--page-message "<text>"` (`\n` starts a line) and `--page-choices "Yes;No"` (`title|second line` per choice), plus `--page-heading`, `--page-first N` and `--page-numbered 1`, it draws a page of choices instead.
