# Building Buddy Kernel

## Status
Implemented (kernel source, linker script, Makefile) but **not yet built
or run** — see `v0.1-implementation-status.md` for why and what's needed
to actually execute it.

## Flow
```
make            → compiles kernel/core + kernel/drivers C sources with
                   x86_64-elf-gcc, assembles kernel/arch/x86_64/boot/entry.asm
                   and kernel/arch/x86_64/cpu/halt.asm with nasm,
                   links via kernel/arch/x86_64/linker.ld → build/kernel.elf
make iso        → stages build/kernel.elf + boot/limine/limine.conf +
                   vendored Limine binaries into build/iso_root, runs
                   xorriso + the Limine deploy tool → build/buddy-os.iso
make run        → make iso, then boot it in QEMU
make run-debug  → make iso, then boot it in QEMU with the GDB stub (-s -S)
make clean      → removes build/ artifacts
```
Equivalently: `scripts/build.sh` (== `make iso`), `scripts/run.sh --target
qemu|qemu-debug|vbox`, `scripts/clean.sh`.

## Prerequisite: vendoring Limine
`make iso` expects Limine v12.5.1 binaries under `boot/limine/vendor/` —
see `boot/limine/README.md` for the exact clone command. This is not
fetched automatically; there is no network access assumed by the build
itself.

## Failure behavior
- Missing cross-toolchain → build fails immediately with a clear message
  naming the missing binary (not a generic compiler error).
- Any compilation error stops the build; there is no "best effort" partial
  kernel image.

## Dependencies
See `docs/development/development-environment.md` for the full tool list.
The Makefile does not attempt to auto-install anything — it checks for
required binaries on `PATH` and fails with a clear message if absent.

## Output artifacts
- `build/kernel.elf` — unstripped kernel binary (built with `-g`, never
  stripped — the only copy of the debug symbols), used directly by QEMU +
  GDB for debugging.
- `build/buddy-os.iso` — bootable ISO, used by both QEMU acceptance runs and
  the VirtualBox acceptance gate. Same artifact, both targets — see
  ADR-0003.
