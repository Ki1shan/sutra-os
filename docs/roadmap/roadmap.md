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

**v0.3 COMPLETE — QEMU-PROVEN (2026-08-25).** Process/thread model,
cooperative round-robin scheduler (real `context_switch()`, verified via
a real-executed host twin), permanent interrupt infrastructure
(IDT/PIC/PIT), and timer-driven preemptive scheduling are all implemented
and verified in real QEMU (interleaved 1/2/3 preemption output, zero
faults — see ADR-0012). A real, reproduced architectural bug (shared
intrusive-list field between the process's thread list and the
scheduler's ready queue, silently corrupting one when the other churned)
was found via integration testing and fixed at the root, not worked
around. Tagged `v0.3-stage-f-complete`. See
`docs/development/v0.3-implementation-status.md` and ADR-0012.

**v0.4 CLOSED / FROZEN — QEMU-PROVEN (2026-08-26).** System calls, IPC,
and kernel/userspace separation, built as sub-stages F-A…F-F and each
gated on real QEMU evidence (no stage declared complete on host tests
alone):
- **F-A** kernel-owned GDT+TSS; **F-B** kernel-authored VMM (map/translate/
  unmap + demand-fault recovery); **F-C** first ring-3 entry; **F-D**
  `int 0x80` syscalls (`sys_write`/`sys_exit`, validated user pointers);
  **F-E** blocking bounded cross-process IPC; **F-F** separation as a real
  security boundary — a bad ring-3 program is *terminated*, not allowed to
  halt the kernel (fault-driven ring-3 termination + W^X + NX; four
  illegal accesses each caught, classified by CR2/#PF-error-code, and
  contained; kernel survived and resumed IPC + preemption).
- Host suite **254/254, 0 failures** across 10 suites; clean freestanding
  build; `nm` shows no implicit `memcpy`/`memset`. Tagged `v0.4-complete`.
  Full history and per-stage QEMU evidence in
  `docs/development/v0.4-implementation-status.md`; design decisions in
  ADR-0012 (preemption baseline) and **ADR-0013** (F-F termination/W^X/NX).
- **Standing verification boundary (unchanged since v0.3):** all of v0.3
  and v0.4 are proven under **QEMU/TCG only**. **VirtualBox, bare-metal,
  KVM acceleration, and long-duration runs remain UNVERIFIED** — not
  silently upgraded. (v0.2 remains the last milestone independently
  validated on real hardware incl. VirtualBox.)

**Next: v0.5** — storage, filesystem, devices, keyboard, timer,
networking. Not started.
