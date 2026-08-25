# ADR-0003: Testing Strategy — QEMU for Debug, VirtualBox for Acceptance

## Status
Accepted.

## Context
The original spec mandates VirtualBox as the test environment. VirtualBox is
a reasonable acceptance target (closer to "does this work on a real-ish
machine") but is a poor fast-iteration debug environment: no first-class GDB
stub workflow, slower start/stop cycle, less scriptable.

## Decision
Use a two-tier testing strategy:
1. **QEMU** — primary inner development loop. Fast boot, `-serial stdio` for
   trivial serial capture, `-s -S` GDB stub for breakpoint-level debugging
   with `x86_64-elf-gdb` against the unstripped kernel ELF.
2. **VirtualBox** — mandatory acceptance/integration gate. A v0.1 build is
   not considered done until it boots successfully in VirtualBox, per the
   original spec. `VBoxManage debugvm` is available as a fallback if a
   failure reproduces in VirtualBox but not QEMU.

## Consequences
- Same bootable ISO artifact is used for both — no divergent build paths for
  "QEMU version" vs "VirtualBox version."
- Debugging happens almost entirely in QEMU; VirtualBox runs are for
  verification, not diagnosis, keeping the VirtualBox dependency lightweight
  in the day-to-day loop.
- Test script (`scripts/run.sh`) should support both targets via a flag
  rather than being two separate scripts, so the acceptance test and the
  debug run stay in sync.

## Alternatives considered
- **VirtualBox only:** rejected — satisfies the letter of the original spec
  but makes the debug loop materially slower with no compensating benefit,
  since QEMU + VirtualBox both ultimately boot the same ISO.
- **QEMU only:** rejected — the spec's acceptance bar is explicitly
  VirtualBox, and QEMU/VirtualBox occasionally diverge on real hardware
  emulation edge cases (timers, BIOS quirks) that are worth catching before
  calling v0.1 done.
