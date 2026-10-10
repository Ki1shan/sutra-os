# Development Environment

## Host assumptions
- Linux development host (any modern distro with standard build tooling), or a
  compatible POSIX shell environment such as WSL.
- `HOST_CC` (normally host `gcc`) builds the native regression tests only.
- The target build has an explicit toolchain profile. The preferred profile is
  `TARGET_TOOLCHAIN=cross` with a real `x86_64-elf` compiler. The supported
  `TARGET_TOOLCHAIN=host` profile is Option B for machines without that
  cross-compiler: it uses host GCC with the existing freestanding flags and is
  valid for the current x86_64/QEMU build, but it is not equivalent to a
  cross-compiler.

## Required tools
| Tool | Purpose |
|---|---|
| `x86_64-elf-gcc` / `x86_64-elf-binutils` | Preferred cross-compiler and binutils, built from source for the `x86_64-elf` target |
| `nasm` | Assembler for boot-critical asm |
| `x86_64-elf-gdb` | Debugger matched to the cross-toolchain |
| `qemu-system-x86_64` | Fast inner-loop boot/debug target |
| `VirtualBox` + `VBoxManage` | Mandatory acceptance/integration target |
| `xorriso` | Bootable ISO generation (driven by Limine's installer) |
| `make` | Build driver |
| `git` | Version control (local/private for now) |
| Limine (bootloader binaries + headers) | Boot protocol implementation, vendored or fetched per `boot/limine/README.md` |

## Status
This document describes what Phase 1 needs. It was written and the kernel
source implemented against these requirements, but none of these tools
were actually available in the environment that did the implementation
(no network access, none pre-installed) — see
`v0.1-implementation-status.md` for the exact gap and what running the
build on your own machine needs to confirm.

## Toolchain policy
The Makefile keeps host and target roles separate:

```sh
make test                                             # HOST_CC; native tests
make all                                              # Option B host target
make TARGET_TOOLCHAIN=cross all                      # x86_64-elf target
make TARGET_TOOLCHAIN=cross TARGET_PREFIX=/opt/cross/bin/x86_64-elf- all
```

The target variables are independently overrideable:
`TARGET_CC`, `TARGET_LD` (the compiler driver used for linking), `TARGET_OBJCOPY`,
and `TARGET_AS`. `HOST_CC` is never used by kernel or userspace recipes.
`CC=gcc LD=gcc` remains a compatibility spelling for the target compiler and
linker, but new scripts should use the explicit `TARGET_*` names.

`check-target-toolchain` runs before target compilation. In the cross profile it
requires `TARGET_CC -dumpmachine` to report `x86_64-elf`; in the host profile
it requires an x86_64 host compiler and prints a warning identifying the
non-cross build. `check-host-toolchain` is used by `make test` independently.

## Building the cross-toolchain
Follow the standard OSDev "GCC Cross-Compiler" process:
1. Build/install a matching `binutils` targeting `x86_64-elf`.
2. Build/install `gcc` targeting the same triple, configured
   `--without-headers` (freestanding, no libc).
3. Verify with `x86_64-elf-gcc -v` and confirm the target triple.

Exact version pins (binutils/gcc/nasm/qemu versions) are recorded in
`toolchain/README.md` once selected and tested — not guessed here in
advance, to avoid documenting version numbers that turn out to be wrong on
first build.

## Why the host profile is explicit
A host-targeted compiler still assumes the host target ABI even when passed
`-ffreestanding`; it is not a substitute for `x86_64-elf-gcc`. Option B exists
to preserve the project's established freestanding x86_64/QEMU build where a
cross-toolchain is unavailable, while making that tradeoff visible and
checkable. Use the cross profile for release, portability, or new architecture
work. See ADR-0004.
