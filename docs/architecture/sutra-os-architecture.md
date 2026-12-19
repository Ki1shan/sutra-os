# SUTRA OS — System Architecture (current state)

**Status: Phases 1–4 complete and proven.** This document describes the
system as it IS — every claim names the gate or document that proves it.
The milestone-organized status notes live under `docs/development/`; the
long-term vision lives in `buddy-os-architecture.md` and is clearly marked
as directional.

## What SUTRA is

A from-scratch x86_64 operating system — freestanding C and assembly, no
libc anywhere in kernel or payloads — whose userspace runs its own AI
inference. The design rule that shapes everything: **inference lives in
ring 3, never in the kernel.**

```
┌──────────────────────────────────────────────────────────────┐
│ ring 3:  INIT (desktop/terminal/chat)  ·  AI_SVC  ·  apps    │
│          Qwen3-0.6B inference runtime (28 layers, BF16)      │
│          package installer · TLS 1.3 client · net test       │
├──────────────────────────────────────────────────────────────┤
│ kernel:  scheduler · processes · VMM/PMM · VFS (FAT16)       │
│          capability system · syscall dispatcher · audit      │
│          drivers: ATA, RTL8139, framebuffer, keyboard, mouse │
│          IPC channels · AI bridge (COM2 frame protocol)      │
├──────────────────────────────────────────────────────────────┤
│ Limine v12.5.1 (BIOS + UEFI boot; vendored, see notices)     │
└──────────────────────────────────────────────────────────────┘
```

## Boot and platform

- Limine v12.5.1 supplies BIOS and UEFI boot, memory maps, and the initial
  framebuffer (see ADR-0002, ADR-0006).
- The kernel is higher-half, RX/R/RW segmented link, base-revision Limine
  requests only (`kernel/arch/x86_64/linker.ld`,
  `docs/architecture/buddy-kernel-architecture.md`).
- Display starts at the Limine-provided mode; the Dispi interface is probed
  generically (QEMU std VGA and VBoxVGA share it) and desktop resolution is
  changed at runtime only through modes the hardware verified by readback.

## Kernel subsystems

| Subsystem | Where | Proof |
|---|---|---|
| Memory: PMM + VMM, higher-half | `kernel/mm/`, `kernel/arch/x86_64/mm/` | host unit tests; lifecycle leak-per-PID proof (`v0.8_lifecycle_test.py`) |
| Processes/threads/scheduler | `kernel/proc/` | SMP bring-up, 4-vCPU discovery proof (`v0.8_smp_test.py`) |
| VFS + FAT16 | `kernel/fs/` | read/write/create/delete/rename gates; 64 KB-cluster volumes to ~3.9 GB (`test_fat64`) |
| Network | `kernel/net/`, `drivers/rtl8139.c` | real DNS→TCP→HTTP fetch from ring 3 (`phase2_network_fetch_test.py`) |
| Capabilities | `kernel/security/capability.c` | denial is kernel-enforced, not test-asserted (`v0.8_cap_test.py`) |
| Syscall dispatcher | `kernel/arch/x86_64/cpu/syscall.c` | 54+ syscalls; ABI documented at each definition |
| IPC | `kernel/ipc/` | block/resume roundtrip proof (`v0.8_ipc_test.py`) |
| Audit | kernel security layer | deny records for missing capabilities |

### Known ABI asymmetry (documented, deliberate, tested)

`sys_file_open` returns **raw VFS codes** (`VFS_EEXIST == -8`) while
`sys_mkdir`/`sys_rename`/`sys_unlink` map to Linux errno values
(`EEXIST == 17`). `sys_file_write` caps one call at 512 bytes and returns
per-call progress. Every userspace caller that touches these paths must be
written against this reality; the package installer and Recycle Bin both
carry comments and tests pinning it.

## Ring 3

- **INIT** — the desktop: wallpaper, windows, terminal, chat panel,
  Settings (including live display-mode switching), Apps launcher, and the
  display-poll loop that follows host window resizes.
- **AI_SVC** — the AI service. Publishes a typed tool registry over the
  native bridge; every mutating tool requires operator HMAC approval, and an
  unapproved action is refused at the wire before execution. Inference calls
  the userspace runtime; the kernel never executes the model.
- **Qwen runtime** — on-guest tokenizer → 28-layer transformer → sampling →
  detokenize → streamed tokens. Full-resident profile holds all weights in
  guest RAM (4096 MiB profile).
- **.SUTRA packages** — 52-byte header (magic, version, lengths, 32-byte
  payload SHA-256) + key:value manifest + raw ELF payload. The installer
  hash-verifies before writing anything, re-reads and re-verifies after,
  moves replaced apps to the Recycle Bin, and removes partial files on any
  mid-write failure. Proven by `tests/integration/pkg_install_qemu_test.py`,
  including a post-mortem byte-compare performed with an external FAT stack
  after the VM is dead.

## The bridge (AI wire protocol)

Native COM2 framing: magic `SUTA`, 20-byte header, versioned schema, CRC.
Kinds: HELLO / TOOLS / ACTION / RESULT / ERROR / CANCEL / APPROVAL. The
service publishes every tool with its required capabilities, argument
specification, contract, and policy; approvals are HMAC-SHA256 over the
action frame bound to a per-session challenge. Schema contract is pinned by
`tests/kernel/test_bridge.c` (byte-exact with the C encoder).

## Safety model

1. Model output is **data**, never authorization. Every AI-originated action
   crosses: schema validation → registry capability check → handler →
   capability-checked syscalls → audit.
2. Mutating tools require an operator approval signed per session key; the
   key is deployment input (`AI_KEY.BIN`), never compiled into the service.
3. Capabilities are granted per-path policy intersected with the spawner's
   own caps — a child can never exceed its parent.
4. No handler accepts an unrestricted shell command string.

## Hardware requirements and measured inference performance

| Profile | Guest RAM | Where measured | Result |
|---|---|---|---|
| Regression/tests | 256 MiB | QEMU, any x86_64 host | full `make test` + all Phase 4 gates |
| Full-resident model (QEMU) | 4096 MiB | QEMU TCG (software emulation) | chat gate PASS: prompt 1 answered at 206 s, prompt 2 at 324 s, end-to-end from VM start |
| Full-resident model (VirtualBox BIOS) | 4096 MiB, 4 vCPU | real VBox host | chat gate PASS: gate 188.5 s and 189.3 s (two consecutive runs); chat reply at 116.2 s host time |
| Full-resident (VirtualBox, 1 vCPU baseline) | 4096 MiB | same host | gate 1,965.7 s (diagnostic baseline) |

Stage-level detail (prefill 244,680 ms for 40 tokens on 1 vCPU; MLP ≈ 58.6%,
Q/K/V ≈ 28.8% of prefill; decode-stage per-token ranges) lives in
`docs/development/production-inference-acceptance.md`. **Honesty rules that
doc enforces, repeated here:** guest-side timing telemetry is not currently
trustworthy (timer-path defect), stage numbers are diagnostic shares rather
than controlled measurements, and no performance claim is made that the
harness did not measure from the host side.

Host needs: any x86_64 machine with virtualization-capable QEMU
(`qemu-system-x86_64`) and, for VirtualBox acceptance, a host with
`VBoxManage`. The model disk is ~2 GB; the model package ~1.2 GB.

## Known limitations (stated, not hidden)

- **VirtualBox inference acceptance is not automated in CI** — it requires a
  host with `VBoxManage`; the harness runs unattended on such a host.
- **`web.*` AI tools are honestly unimplemented** in the registry: packages
  are local-only (.SUTRA) because a guest TCP stack for the *service* path
  is future work. Userspace fetch over the kernel stack is proven and
  separate from this registry row.
- **Guest timer telemetry is unreliable** (see the caveats above); kernel
  wall-clock measurement inside the guest should not be trusted for
  performance claims yet.
- **One AI-service process**: the service is single-instance; multi-service
  isolation is future work.
- **SMP scaling of inference is unproven**: the transformer loops are
  sequential; the 4-vCPU wall-time improvement does not demonstrate
  parallel matrix math.
- The stale full-pipeline gate `v0.8_ai_service_test.py` predates several
  registry changes and is being modernized separately; the newer focused
  gates cover the same contract piecewise.

## Reproducible build and release

`make release` enforces: strict cross-toolchain (REFUSES the host fallback),
double clean-build with SHA-256 comparison of every build artifact, and a
boot validation that requires reaching `INIT DONE`. CI (`.github/workflows/ci.yml`)
runs the host suite and the QEMU acceptance gates from a clean tree on every
push and PR; the model-dependent chat gate runs on maintainer machines
before tagging, because CI runners should not need 1.2 GB of weights.
