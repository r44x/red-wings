# formats/ (console-specific: empty in the template)

Everything needed to read the user's dumps, written here (no libraries): containers (cue/bin, ISO, CHD, NSP/XCI ...), compression (inflate, LZMA, FLAC, LZ4, Zstandard ...), crypto (AES, SHA) and the game's own archives.

- Read every level of a dump through one abstraction (Penguin's `storage`: a readable range over the level below), so new formats stack without temporary files.
- Identify versions by content: hashes of the data, IDs, build IDs. Never by file name.
- `--cli scan`, `identify`, `verify` (every block against the dump's own hashes), `extract`.
- Tests use hand-built images and published test vectors only, never game data.
- Keys are loaded only from the games folder, the data folder, `keys_path` or `--keys`; never printed or logged.
