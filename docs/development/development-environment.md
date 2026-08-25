# Development Environment

## Host assumptions
- Linux development host (any modern distro with standard build tooling).
- Host `gcc`/`clang` is used only to *build the cross-toolchain itself* —
  never to build kernel code directly. See ADR-0004.

## Required tools
| Tool | Purpose |
|---|---|
| `x86_64-elf-gcc` / `x86_64-elf-binutils` | Cross-compiler and binutils, built from source for the `x86_64-elf` target |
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

## Why no host-gcc fallback
A host-targeted compiler assumes a hosted environment (host ABI, host
startup files, host libc availability) even when passed `-ffreestanding`.
The build is intentionally configured to fail loudly if the cross-toolchain
isn't on `PATH`, rather than silently degrading to something that isn't
actually a valid kernel build. See ADR-0004.
