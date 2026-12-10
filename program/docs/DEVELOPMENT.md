# Developing Red Wings

The players' README is [README.md](../../README.md). This page is how to build Red Wings, run it from the command line and find your way around the code. How each part works, what the dumps showed and what's next are in [DESIGN.md](DESIGN.md).

## Build

**Windows.** Install the tools once, from PowerShell:

```powershell
winget install --id Git.Git -e
winget install --id Microsoft.VisualStudio.2022.BuildTools -e --override "--wait --passive --add Microsoft.VisualStudio.Workload.VCTools --add Microsoft.VisualStudio.Component.VC.CMake.Project --includeRecommended"
```

Then run `program\scripts\bootstrap.bat` once (it fetches SDL3 and TinyCC) and double-click **`rebuild.bat`**: it finds Visual Studio, builds, runs the tests and starts Red Wings. By hand, in **Developer PowerShell for VS 2022**:

```powershell
cd program
cmake --preset windows-msvc
cmake --build --preset windows-msvc
```

**Linux.** You need `git cmake ninja-build gcc` and SDL3's usual development packages (the list is in [.github/workflows/ci.yml](../../.github/workflows/ci.yml)).

```sh
./program/scripts/bootstrap.sh        # first time only
cd program
cmake --preset linux-release
cmake --build --preset linux-release
```

The build puts `rw` (`rw.exe`, and `rw-cli.exe` for the command line) and its compiler, `rw-tcc`, in `builds/`. Run the tests with `ctest --preset <preset>` from `program/`; they need no game data. Check warnings with a clean build in a separate folder and `-DRW_WERROR=ON`; GCC with `cmake --preset windows-gcc`; the Linux-only code with `program/scripts/posix_check.sh` under MSYS2.

Game data never enters the repository: no dumps, no decrypted `EBOOT.BIN`, no extracted files, screenshots of the game or generated C (`.gitignore` keeps `games/`, `builds/` and `recompiled/` out). Put your own dumps and their decrypted `EBOOT.BIN`s in `games/`, in any names and subfolders: they are recognised by content.

## Command line

```sh
rw --cli help                    # every command
rw --cli scan [folder]           # identify every dump and decrypted EBOOT.BIN in a folder
rw --cli identify <file>         # a dump (ISO, CHD, disc folder) or a decrypted EBOOT.BIN
rw --cli verify <file>           # every file of a dump against its recorded hashes
rw --cli boot <version> --vblanks 3000 --shots 600   # 3000 vblanks headless, a screenshot every 600 in <data>/shots
rw --cli recompile <version>     # the game's code as C, built by rw-tcc
rw --cli overlay-shot --out x.png --size 480x272 --tab controls   # a picture of the F1 overlay
rw --cli launcher-list [folder]  # the versions and their state, as the launcher shows them
rw --cli prepare [version]       # recompile a version (what the launcher's Recompile runs)
rw --cli prepare --setup --game=<dump> --eboot=<file>   # RecompLauncher's setup step
rw --play [version]              # play without the launcher
rw --cli launcher-shot --demo psp --out x.png   # a picture of the launcher
```

The F1 overlay is defined by `program/overlay.json` ([OVERLAY.md](OVERLAY.md)); the build checks it and writes RecompLauncher's settings from it. The launcher ([LAUNCHER.md](LAUNCHER.md)) gets its versions from `src/launcher/launcher_project.c`; `RW_LAUNCHER_DEMO=switch` (or `psp`, `saturn`, `recompiling`) opens it with the design boards' made-up versions. `overlay_demo.bat` opens a test window where F1 shows the overlay with the design's settings.

On Windows, use `rw-cli.exe` for these, so the terminal shows the output. Versions are named by their title ID: `ULUS10560`, `ULES01521`, `NPJH50414`. Every option of `boot` (scripted input, tracing, sound to WAV, sharp text) is in `rw --cli help`.

**Deep test.** `python program/scripts/deep_test.py` plays scripted routes on every version found in `games/` (title, new game, save, load, the Mist cave, Kaipo) and compares the screenshots with the accepted baseline; the report is `recompiled/deep-test/report.html`. Run it after any change that can affect the game.

**RecompLauncher.** `program/packaging/recomplauncher.json` is what RecompLauncher reads: the setup step's inputs, the commands, the settings (written from `overlay.json` at every build) and the save folders. DESIGN.md, "RecompLauncher", explains it.

## Where data lives

Recompiled games, settings and logs live in `recompiled/` when Red Wings runs from this repository's layout. A copy outside it uses `%APPDATA%\Red Wings` on Windows or `~/.local/share/rw` on Linux; `--portable` keeps them in `data/` next to the program, and `--data <folder>` (or RecompLauncher's `RECOMPLAUNCHER_DATA`) puts them in that folder.

## Folders

```
games/          your dumps and decrypted EBOOT.BINs (not committed)
builds/         rw, rw-cli, rw-tcc (built here, shipped as releases, not committed)
recompiled/     recompiled games, settings, saves and logs (not committed)
libs/           external code: SDL3 and TinyCC (git submodules)
program/        Red Wings itself: CMakeLists.txt, src/, tests/, scripts/, docs/
rebuild.bat     Windows: build, test and start
overlay_demo.bat  Windows: the overlay in a test window
```

## Licences

Red Wings is MIT-licensed. It uses [SDL3](https://libsdl.org) (zlib), [TinyCC](https://github.com/TinyCC/tinycc) (LGPL 2.1), the fonts Inter Tight, Space Grotesk, JetBrains Mono and Noto Sans JP for the launcher and menus, and Zen Kaku Gothic New, Zen Old Mincho and Felipa for sharp text (SIL OFL 1.1; Felipa's licence reserves its name) and [Kenney](https://kenney.nl)'s Input Prompts (CC0). TinyCC is built as a separate program, `rw-tcc`, and must never be linked into Red Wings. SDL3 and TinyCC are git submodules in `libs/`: `program/scripts/bootstrap.bat` (or `.sh`) fetches them; the fonts and the prompts are baked into headers in `libs/fonts` and `libs/kenney`.
