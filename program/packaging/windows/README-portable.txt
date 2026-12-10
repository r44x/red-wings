Red Wings @VERSION@ - Final Fantasy IV: The Complete Collection on PC, Windows x64, portable
https://github.com/r44x/red-wings

Red Wings recompiles the PSP game's own code into native code on your PC, from your own
disc. This download contains no game data: you need your own copy of the game.

WHAT YOU NEED
- Windows 10 or 11, 64-bit.
- Your own dump of Final Fantasy IV: The Complete Collection: USA (ULUS-10560), Europe
  (ULES-01521) or Japan (NPJH-50414, UMD or PSN), as an .iso, a .chd or a folder of the
  disc's files.
- The decrypted EBOOT.BIN of that dump, made with your own PSP decryption tool (Red Wings
  never decrypts anything). EBOOT.BIN.dec or an .elf is fine too.
- Nothing else: no PSP firmware, no emulator, no Visual C++ runtime to install.

HOW TO PLAY
1. Unzip this folder anywhere and start rw.exe.
2. Press Open games folder and put your dump and its decrypted EBOOT.BIN there
   (subfolders and any file names are fine). Keep them there: the game reads the disc
   while it plays.
3. Select your version and press Recompile (a few seconds) the first time, then Play.
4. In the game, F1 (or L3+R3 on a gamepad) opens the menu: video, audio, controls, saves,
   restart and quit. The game pauses while it's open.

CONTROLS (change them under F1 > Controls)
  PSP              Keyboard            Gamepad
  D-pad            arrow keys          D-pad
  Analog stick                         left stick
  Cross / Circle   X / Z               A / B
  Square / Tri.    S / A               X / Y
  L / R            Q / W               LB / RB
  Start / Select   Enter / Backspace   Start / Back
On the Japanese version, Circle confirms and Cross cancels, as on a Japanese PSP.

This is the portable version: your recompiled games (about 210 MB each), saves, settings
and logs stay in the "data" folder next to rw.exe, so the whole folder can live on a USB
drive or be moved as one. Saves are in data\memstick (F1 > Saves opens it). Delete
portable.txt to use %APPDATA%\Red Wings instead, like the regular download.

WHAT'S IN THIS FOLDER
- rw.exe         the launcher and the game window
- rw-cli.exe     the same program for the command line (rw-cli --cli help)
- rw-tcc.exe     TinyCC, the C compiler Red Wings uses to build the recompiled code
- tcc\           headers rw-tcc needs
- LICENSE        Red Wings' licence (MIT)
- licenses\      the licences of the parts Red Wings includes:
    SDL3          zlib licence (libsdl.org)
    TinyCC        GNU LGPL 2.1 (rw-tcc.exe). Its source is the TinyCC project at
                  https://github.com/TinyCC/tinycc, commit @TCC_COMMIT@,
                  also linked from the Red Wings repository (libs/tinycc).
    Fonts         Inter Tight, Space Grotesk, JetBrains Mono, Noto Sans JP (the menus),
                  Zen Kaku Gothic New, Zen Old Mincho, Felipa (sharp text):
                  SIL Open Font License 1.1
    Prompts       Kenney's Input Prompts: CC0
- portable.txt   turns on portable mode (data next to rw.exe)
- recomplauncher.json   setup and settings for RecompLauncher (recomplauncher.com)

This is an early release: expect rough edges. Automated tests play Final Fantasy IV's
opening hours on every version, but nobody has played a whole game through yet.

Red Wings is an independent fan project. It is not affiliated with, endorsed by or
sponsored by Square Enix or Sony. Final Fantasy IV is (c) Square Enix; PSP is a trademark
of Sony Interactive Entertainment.
