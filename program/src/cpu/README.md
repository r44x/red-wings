# cpu/ (console-specific: empty in the template)

One folder's worth per guest CPU (SBPC: `sh2/`, `m68k/`; Penguin: `a32` + NEON):

- `<cpu>.h` / `<cpu>_state.h`: the CPU state (registers, flags, pc, cycle or step count). Copied next to `rw-tcc` for generated code.
- `<cpu>_ops.h`: the semantics of each instruction as `static inline` functions, used by **both** the interpreter and the generated C, so they can't disagree. Copied next to `rw-tcc`.
- `<cpu>_decode.c`, `<cpu>.c`: decoder and interpreter (the reference; the recompiler is checked against it).
- Tests: hand-assembled encodings per instruction (`tests/test_cpu.c`), and the random interpreter-vs-native test (`tests/test_recomp.c`) once the recompiler exists (phase 4).

Write it from the CPU's reference manual (`CLEAN_ROOM.md`).
