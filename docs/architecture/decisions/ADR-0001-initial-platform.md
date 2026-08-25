# ADR-0001: Initial Platform — x86_64, BIOS-first

## Status
Accepted.

## Context
Buddy OS needs a first target architecture and firmware mode to make v0.1
tractable. The long-term roadmap wants portability, but v0.1's only job is
to boot and print a message.

## Decision
- Target x86_64 exclusively for v0.x. No ARM64/RISC-V work, no
  architecture-abstraction layer yet.
- Target BIOS boot for the v0.1 VirtualBox/QEMU acceptance test. UEFI is not
  implemented now but is not architecturally blocked later (see ADR-0002).

## Consequences
- All arch-specific kernel code lives under `kernel/arch/x86_64/` from day
  one, so a future port doesn't require restructuring, only addition.
- No code is written today that assumes BIOS specifically outside the boot
  glue itself — the kernel entry point receives a bootloader-provided info
  structure and shouldn't care which firmware produced it.

## Alternatives considered
- **Multi-arch from day one:** rejected — adds abstraction cost with zero
  present benefit; the spec explicitly says not to attempt this in v0.1.
- **UEFI-first:** rejected for v0.1 — more moving parts (GOP framebuffer
  handling, UEFI boot services quirks) for no benefit at the
  "prove it boots" stage. Revisit once Limine's UEFI path is exercised.
