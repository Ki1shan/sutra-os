# Buddy OS Roadmap (directional)

This roadmap describes direction, not a commitment to implement ahead of
schedule. Per project philosophy, no milestone's functionality is built
before its own milestone starts — including the AI/security/desktop
layers below, which exist here for context only.

| Milestone | Scope |
|---|---|
| **v0.1** | Bootable Buddy Kernel: Limine boot → long mode → kernel_main → console (VGA+serial) → safe halt. No memory management. |
| **v0.2** | Physical memory management: Limine memmap parsing, bitmap physical frame allocator. Paging deliberately left as Limine provides it — no kernel-owned page tables yet. |
| v0.3 | Threads, processes, scheduler, context switching |
| v0.4 | System calls, IPC, kernel/userspace separation |
| v0.5 | Storage, filesystem, devices, keyboard, timer, networking |
| v0.6 | Userspace, init system, shell, core system services |
| v0.7 | Buddy Runtime — Python-first userspace environment (kernel boundary per ADR-0005) |
| v0.8 | Capability system, policy engine, sandboxing, audit logging |
| v0.9 | Buddy Terminal (natural-language interface) + Buddy Local Intelligence |
| v1.0 | Buddy Desktop + Buddy Platform integration |

## Standing invariants that apply across all future milestones
- AI-generated intent is never itself authorization (enforced starting at
  v0.8, designed for from the start — see `buddy-os-architecture.md`).
- Python-first applies to userspace only, never the kernel (ADR-0005).
- Buddy Platform integrates as a capability-system consumer, not a bypass.

## Current status
**v0.1.0 complete** — Buddy Kernel boots, prints the success message
legibly via a Limine framebuffer console, and halts safely on both QEMU
and VirtualBox. See `docs/development/v0.1-implementation-status.md` for
the full test matrix and evidence.

**v0.2 CLOSED / FROZEN.** Independently validated end-to-end on real
hardware: `make clean && make`, `make test` (31/31), ISO generation,
QEMU boot + real-Limine PMM runtime check, VirtualBox boot + real-Limine
PMM runtime check — all PASS. No known v0.2 implementation blocker
remains. Full history (including the real bugs found and fixed along
the way — an allocator invalid-free bug, an SSE code-generation fault,
and a Makefile build-system collision) is in
`docs/development/v0.2-implementation-status.md` and ADR-0008 through
ADR-0011.

**v0.3 IN PROGRESS — Stages A through F implemented, extensively
host-verified (126/126 tests, real execution), NOT YET verified on real
hardware.** Process/thread model, cooperative round-robin scheduler
(real `context_switch()`, verified via a real-executed host twin),
permanent interrupt infrastructure (IDT/PIC/PIT), and timer-driven
preemptive scheduling are all implemented. A real, reproduced
architectural bug (shared intrusive-list field between the process's
thread list and the scheduler's ready queue, silently corrupting one
when the other churned) was found via integration testing and fixed at
the root, not worked around. See
`docs/development/v0.3-implementation-status.md` and ADR-0012 for the
complete picture, what's proven, and what only a real QEMU/VirtualBox
boot can still confirm.
