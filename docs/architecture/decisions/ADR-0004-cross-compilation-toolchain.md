# ADR-0004: Cross-Compilation Toolchain

## Status
Accepted.

## Context
The host compiler targets the host OS's ABI (e.g. Linux ELF with libc
assumptions) and is not suitable for freestanding kernel code. A dedicated
cross-toolchain is required, built per the standard OSDev cross-compiler
process rather than relying on host-installed `gcc`.

## Decision
- **Compiler:** `x86_64-elf-gcc`, built from source targeting the bare
  `x86_64-elf` triple (no OS, no libc assumptions).
- **Binutils:** `x86_64-elf-binutils` (as, ld, objcopy, etc.), same triple.
- **Assembler:** NASM, for the small amount of hand-written assembly (entry
  stub, low-level CPU setup). Chosen over GAS/AT&T syntax for readability in
  the small boot-critical sections; this is a style choice, not a functional
  requirement — GAS remains an option if the team prefers a single
  toolchain surface.
- **Linker:** GNU `ld`, invoked via `x86_64-elf-gcc -nostdlib -nostartfiles
  -T linker.ld`, using an explicit linker script (see kernel architecture
  doc).
- **Debugger:** `x86_64-elf-gdb`, matched to the cross-toolchain so symbol
  handling matches the target ELF format exactly.
- **Build driver:** plain Make. A meta-build system (CMake/meson) is
  rejected as unnecessary complexity for a v0.1 source tree of a handful of
  files — revisit if/when the source tree's size and platform matrix
  actually justify it.

## Consequences
- Toolchain build steps must be documented and reproducible
  (`docs/development/development-environment.md`) since it's not a package
  manager install on most distros.
- The build explicitly fails if the cross-toolchain isn't present rather
  than silently falling back to host `gcc` — a host-compiled "kernel" would
  not be a kernel at all (wrong ABI, likely links against host libc
  incidentally).

## Alternatives considered
- **Host GCC with `-ffreestanding`:** rejected — `-ffreestanding` changes
  language assumptions but does not change the target triple; the compiler
  still assumes the host's default target and can still pull in
  host-specific behavior. A real cross-compiler avoids this class of bug
  entirely rather than relying on flags to approximate freestanding
  behavior.
- **LLVM/Clang cross-compilation:** viable alternative, not rejected on
  technical grounds, just not chosen — GCC cross-toolchain has the deeper
  OSDev-community prior art for this exact bring-up phase. Worth
  reconsidering later if LLVM-specific tooling (e.g. sanitizers) becomes
  relevant.
