# CLAUDE.md: working on Red-Wings

The rules and the method come from `../CLAUDE.md` (the PCUP playbook): read it first. This file adds what is particular to Red-Wings; a PCUP rule is overridden here only when a line says "Overrides PCUP".

Read `program/docs/DESIGN.md` next: it is the single reference (intake, phases, decisions, how each part works, supported versions, what the dumps showed, known gaps and next steps).

Layout: `Red-Wings/` is the repository. `program/` is the project itself (CMake, src, tests, scripts, docs), `libs/` the external submodules (SDL3, TinyCC) and the launcher font, `games/` the user's dumps and keys, `builds/` the built executables, `recompiled/` the recompiled games and user data. `games/` (except its README), `builds/` and `recompiled/` are git-ignored.

## Project details

- Executables: `rw` (launcher; WINDOWS subsystem on Windows), `rw-cli` (the same program as a console app, Windows only), `rw-tcc` (TinyCC, separate).
- Settings file: `rw.ini` in the data folder. Development switches start with `RW_`.
- Remote: `r44x/red-wings` (private), created with the first commit on 2026-12-06. Tags and releases only when the user asks.
- Run builds from `program\build\windows-msvc\RelWithDebInfo\` with `--data <scratch folder>` (and the games folder as `scan`'s argument until a `--games` option exists), never `builds\`.
- Console: Sony PSP (see `../knowledge/psp.md`). Dumps `.iso` / `.chd` or a folder of the disc's files, plus the user's own decrypted `EBOOT.BIN` (a plain ELF). The project never decrypts and holds no keys. Claude never runs the third-party `pspdecrypt.exe` in the user's `games/` (an executable from outside); the user runs it.

## Checking a change

```
rw --cli help
rw --cli scan [folder]
rw --cli identify <file>        a dump (ISO, CHD or disc folder) or a decrypted EBOOT.BIN
rw --cli verify <file>          a dump: every file against its manifest; an ELF: its hash
rw --cli identify <x.chd>       also shows the CHD's type, codecs and hunk size
rw --cli extract <dump> [dir]   to <data>/<version>/disc, stamp disc.ini last
rw --cli manifest <dump>        file sizes, SHA-1 and first sectors as C, for src/games/versions_files.inc
rw --cli movie <dump> [name]    decodes the disc's movies as fast as it can: ms per frame and a checksum of
                                the pictures (a decoder change must leave every checksum as it was)
rw --cli boot <ver|elf> [n] [--vblanks v] [--shots s] [--shot-from f] [--input a-b:MASK,...]
                                [--trace-hle] [--trace-from v] [--draw-from v] [--watch addr] [--wav f] [--scale 2] [--skip-movies] [--game-font]
                                runs the game headless (a title ID: ULUS10560, ULES01521, NPJH50414; or an ELF path) for n
                                instructions or v vblanks; screenshots to <data>/shots, buttons held
                                over vblank ranges (a-b:MASK/P[/H]: pressed H of every P vblanks); --draw-from: draw
                                nothing before vblank v (5x faster); --watch: 16 bytes of guest memory with each
                                screenshot (Cecil's tile: 08C4F5F8 on USA); prints why it stopped, threads, registers
                                --wav: the sound as a WAV and how much of it isn't silent; --scale 2: the GE also
                                draws at 960x544 and the screenshots are 2x; --skip-movies: every movie ends as it
                                starts (the deep test's routes use it; `title` plays the intro movie); --game-font: with --scale 2, the text
                                drawn with the new font (DESIGN.md, "Text at 2x drawn from a new font")
                                [--dump-ram] [--free a[&m],!b...@v[-w]] [--busy-input MASK/P] [--idle a[&m],!b...]
                                [--settle n] [--walker tile,step/MASK] [--walk t:U137,R106,W60,...]
                                [--hold a[&m],...:MASK/N@t]
                                --dump-ram: the guest RAM next to each screenshot (find flags by diffing states);
                                the rest plays a route that battles and scenes can't break: input only while the
                                game gives control, confirm pulses otherwise (--hold: L+R held first in
                                battles, to run), walks steered by Cecil's tile (W60: wait for control)
                                (DESIGN.md, "Scripted walking"; the deep test's `mist` scenario uses them)
rw --cli disasm <ver|elf> <addr|+off> [count]   disassembles the loaded game
rw --cli recompile <ver|elf> [--recomp-dir d]   the game's code as C, built by rw-tcc into <data>/recomp/<code hash>;
                                boot then runs it (--interp: not) and prints the Code share and new hints
rw --cli launcher-list [folder]  the versions and their state, as the launcher shows them
rw --cli prepare [id]           recompile a version (all found ones without an id), save its picture, stamp last
rw --cli prepare --setup --game=<dump> --eboot=<file>   RecompLauncher's setup step (DESIGN.md, "RecompLauncher"):
                                checks both, copies them to <games>/<id>/, recompiles, writes <data>/prepared.txt last
rw --cli launcher-shot / overlay-shot --out x.png ...   the launcher or the F1 overlay as a PNG
                                (overlay-shot --page-message "<text>" --page-choices "Yes;No": a message page)
rw --play <id> [--from-launcher]   the game window (RW_GAME_SHOT=<bmp> + RW_GAME_SHOT_AT=<vblank>: save the
                                window and quit; RW_GAME_QUIT_AT=<vblank>; --trace=input logs the buttons)
python program/scripts/deep_test.py [--exe-dir <build>] [--only ids] [--scenarios names] [--accept] [--interp]
```

The launcher and the overlay are the template's (PCUP rule): `program/overlay.json` and `src/launcher/launcher_project.c` are Red Wings' own; the rest of `src/launcher/`, `src/ui/` and `src/platform/overlay_*.c` change in `template/` first.

The game window opens a real window and takes the keyboard focus: don't start it while the user is using the PC (a game, typing); keystrokes then reach the game.

The deep test runs after every change that can affect the game (phase 3 on); it recompiles each version first and plays on the recompiled code. After a change to `recomp/` or `cpu/`, also run `test_recomp` with a few `RW_TEST_SEED` values (0 differences), and bump `RW_CODEGEN_VERSION` (generated C) or `RW_MODULE_ABI` (`rw_rt.h`, `alg_cpu`'s layout). Point `--exe-dir` at a build folder when `builds\` is stale.

A build check outside `program\build` must pass `-DRW_COPY_TO_SOURCE=OFF`, or it copies its executables into `builds\`.

Add each new command here as it's written (identify, verify, extract, boot, recompile ...).
