# Third-party code

- `SDL/`: SDL3 (zlib licence), a git submodule pinned by `program/scripts/bootstrap` to the latest release-3.x tag (SBPC and Penguin-Explosion use release-3.4.22), built statically.
- `fonts/`: the overlay's and launcher's fonts, Inter Tight, Space Grotesk and JetBrains Mono, and Noto Sans JP for Japanese text (each under the SIL Open Font License 1.1, `fonts/OFL-*.txt`; none reserves its name). `ui_fonts.h` holds the outlines of the weights in use (Latin-1 and a few symbols); `ui_fonts_jp.h` Noto Sans JP 500 (JIS X 0208, kana and full-width forms, about 3.4 MB in the program, built with `RW_UI_JAPANESE`), both instanced from the variable fonts by `program/scripts/font_to_c.py <folder with the .ttf files>`.
- `kenney/`: Kenney Input Prompts 1.5 (CC0, `kenney/License.txt`), the button prompts. `prompts.h` holds the SVG outlines of the icons in use, written by `program/scripts/icons_to_c.py <kenney_input-prompts folder>`.
- `tinycc/`: TinyCC (LGPL 2.1), a git submodule pinned by bootstrap (SBPC and Penguin-Explosion use e9e9e7f). Built as its own program, `rw-tcc`, which compiles the recompiler's generated C; never linked into `rw`.
