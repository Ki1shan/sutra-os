# Buddy OS

An open-source, AI-native operating system project. Currently in **Phase 0
complete / Phase 1 not started**: architecture and toolchain decisions for
Buddy Kernel v0.1 are locked; the v0.1 kernel itself has not been
implemented yet.

This repository is private/local for now — not published.

## Where to start reading
- `docs/architecture/buddy-kernel-architecture.md` — what v0.1 actually is.
- `docs/architecture/buddy-os-architecture.md` — long-term direction (context
  only, not an implementation plan).
- `docs/architecture/decisions/` — ADRs for every locked technical decision.
- `docs/roadmap/roadmap.md` — milestone sequence.
- `docs/development/` — environment setup, build, and VirtualBox testing.

## Project philosophy
One verified subsystem at a time. No milestone's functionality is built
ahead of its own milestone. See the ADRs for the reasoning behind each
locked decision, including one correction to the original project spec
(x86_64 long mode requires paging — see `buddy-kernel-architecture.md`).

## Status
Phase 0 architecture checkpoint — awaiting approval to begin v0.1
implementation (Phase 1).
