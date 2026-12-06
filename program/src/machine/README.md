# machine/ (console-specific: empty in the template)

The console the game runs on, at the level the project chose at intake:

- **Bare-metal consoles** (SBPC's `saturn/`): memory map, timing (lines, frames, cycles per line), interrupt controller, DMA, timers, video chips, sound chip, input chip, disc controller, a BIOS written in C (no BIOS image).
- **Consoles with an OS** (Penguin's `hos/`): loader, memory and threads, the kernel's supervisor calls, IPC and the services, written at the command level; libraries replaced at their functions where that's simpler (Penguin's NVN).

Rules that held on both projects:
- Unknown registers, services and commands stop or log with their name and number: every gap becomes a precise message.
- Keep runs deterministic for given inputs (fixed clock, scripted input) so the deep test can compare them.
- Keep a feature survey: which hardware features a screen turns on that aren't implemented yet, written to the boot report.
- Every fact found goes into `DESIGN.md` (or `PCUP/knowledge/<console>.md`) with the address or command that showed it.
