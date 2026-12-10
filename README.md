# Red Wings: Final Fantasy IV: The Complete Collection on PC

Play *Final Fantasy IV: The Complete Collection* natively on Windows and Linux. Red Wings turns the game on **your own PSP disc** into a native PC program: no emulator, no PSP firmware. It comes with no game data.

> Red Wings is an independent fan project. It is not affiliated with, endorsed by or sponsored by Square Enix or Sony. *Final Fantasy IV* is © Square Enix; PSP is a trademark of Sony Interactive Entertainment.

## Features

- The collection as it shipped on the PSP, with its music, sound and movies
- A steady 60 frames a second in a window of any size, or full screen
- Sharp text (on by default): the game's text, in English, French and Japanese, drawn again at twice the PSP's resolution from crisp fonts, through fades and menus alike
- Keyboard and gamepads (Xbox, PlayStation, Switch Pro, Steam Deck and others), with rebinding
- An in-game menu (**F1**) for video, audio, controls and saves
- Saves work as on the PSP, kept in a folder you can back up

Red Wings is at an **early stage**. Automated tests play *Final Fantasy IV* from the opening through Baron, the Mist cave, Kaipo and the Underground Waterway on every version, with saving and loading, and start *Interlude* and *The After Years*. Nobody has played a whole game through yet.

## Supported versions

| Version | Product | Status |
|---|---|---|
| USA | ULUS-10560 (UMD) | Early: plays the opening hours in tests |
| Europe | ULES-01521 (UMD) | Early: plays the opening hours in tests |
| Japan 1.01 | NPJH-50414 (UMD or PSN download) | Early: plays the opening hours in tests |

Other versions and other games are refused with a message saying why.

## What you need

- **Your dump of the game:** an `.iso` or `.chd`, or a folder of the disc's files.
- **The decrypted `EBOOT.BIN` of that dump.** The game's code is encrypted on the disc. Decrypt it with your own PSP decryption tool; Red Wings never decrypts anything. A file named `EBOOT.BIN.dec` or `.elf` is fine too.
- Windows 10 or later (x64), or Linux (x86-64, glibc 2.35 or later).

## Download

Get the latest release from the [Releases page](https://github.com/r44x/red-wings/releases): a zip for Windows (nothing to install; the portable zip keeps everything next to `rw.exe`), and an AppImage or a tarball for Linux. Red Wings also works with [RecompLauncher](https://recomplauncher.com), which installs, sets up and updates it for you: pick your disc and its decrypted `EBOOT.BIN`, then press Play.

## Play

1. Start Red Wings. The launcher shows a cartridge for each version it finds in its games folder and its subfolders. If it finds nothing, **Open games folder** opens the folder to put your dump and decrypted `EBOOT.BIN` in.
2. Select your version with Left / Right and press **Recompile**. It takes a few seconds. After that the button reads **Play**. Keep your dump in the games folder: the game reads it while it plays.
3. Press **F1** (or **L3+R3** on a gamepad) at any time for the in-game menu: video, audio, controls, saves, restarting and quitting. The game pauses while it's open.

| PSP | Keyboard | Gamepad |
|---|---|---|
| D-pad | Arrow keys | D-pad |
| Analog stick | | Left stick |
| Cross / Circle | X / Z | A (cross) / B (circle) |
| Square / Triangle | S / A | X (square) / Y (triangle) |
| L / R | Q / W | LB (L1) / RB (R1) |
| Start / Select | Enter / Backspace | Start / Back |

On the Japanese version, Circle confirms and Cross cancels, as on a Japanese PSP. Every button can be changed under **F1 → Controls**.

Your settings, saves and recompiled games are kept in `%APPDATA%\Red Wings` on Windows and `~/.local/share/rw` on Linux (next to the program with the portable zip). Saves are in its `memstick` folder; **F1 → Saves** opens it and can export and import them.

## For developers

Building, the command line and the code layout are in [program/docs/DEVELOPMENT.md](program/docs/DEVELOPMENT.md). How Red Wings works, what the dumps showed, known gaps and next steps are in [program/docs/DESIGN.md](program/docs/DESIGN.md).

## Licence

Red Wings is MIT-licensed. It uses [SDL3](https://libsdl.org) (zlib) and [TinyCC](https://github.com/TinyCC/tinycc) (LGPL), the fonts Inter Tight, Space Grotesk, JetBrains Mono, Noto Sans JP, Zen Kaku Gothic New, Zen Old Mincho and Felipa (SIL Open Font License 1.1), and Kenney's Input Prompts (CC0). Details are in [DEVELOPMENT.md](program/docs/DEVELOPMENT.md#licences).

Red Wings is an independent fan project. It is not affiliated with, endorsed by or sponsored by Square Enix or Sony. *Final Fantasy IV* is © Square Enix; PSP is a trademark of Sony Interactive Entertainment.
