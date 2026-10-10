# Building Buddy Kernel

## Status
Implemented (kernel source, linker script, Makefile) but **not yet built
or run** — see `v0.1-implementation-status.md` for why and what's needed
to actually execute it.

## Flow
```
make            → checks the selected target profile, then compiles
                   kernel/core + kernel/drivers C sources with TARGET_CC,
                   assembles kernel/arch/x86_64/boot/entry.asm
                   and kernel/arch/x86_64/cpu/halt.asm with nasm,
                   links via TARGET_LD and kernel/arch/x86_64/linker.ld
                   → build/kernel.elf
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

## Toolchain profiles and failure behavior
- The default `TARGET_TOOLCHAIN=host` profile is Option B: it preserves the
  established freestanding x86_64 build with host GCC when no cross-compiler is
  available, and prints a warning that it is not a true cross build.
- Use `make TARGET_TOOLCHAIN=cross all` for the preferred `x86_64-elf` profile.
  The target check rejects a compiler whose `-dumpmachine` is not
  `x86_64-elf*`; it does not silently fall back to host GCC.
- Missing target or host tools fail immediately with a clear message naming the
  missing binary (not a generic compiler error).
- Any compilation error stops the build; there is no "best effort" partial
  kernel image.

The target variables are `TARGET_CC`, `TARGET_LD`, `TARGET_OBJCOPY`, and
`TARGET_AS`. Host regression tests use `HOST_CC` and do not depend on the target
profile. The old `CC=gcc LD=gcc` spelling remains supported for existing build
scripts.

## Reproducible VM release

Release mode is intentionally stricter than development mode. The pinned
contract in `toolchain/manifest.json` is checked before any release build:

```sh
make release
```

This performs an exact `x86_64-elf` compiler/binutils check, two independent
clean builds (with deterministic metadata), and a headless QEMU boot check
that requires `INIT DONE`. If the real cross compiler or QEMU is unavailable,
the command fails; the host fallback is never substituted. Set
`SOURCE_DATE_EPOCH` to the release timestamp when producing a release.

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
