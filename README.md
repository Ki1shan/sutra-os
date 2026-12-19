# SUTRA OS

SUTRA OS is a from-scratch x86_64 operating system — freestanding C and
assembly, no libc in kernel or payloads — whose userspace runs its own AI
inference. The model executes **in ring 3, never in the kernel**; AI-originated
actions cross a typed registry, a capability check, and an audit log before
they can touch the system, and mutating tools require operator approval.

## What works today (proven, not claimed)

Every claim below is backed by a gate that builds from current source and
runs against the real OS (`make test`, `tests/integration/`):

- **Boots on QEMU and VirtualBox** (Limine v12.5.1, BIOS + UEFI).
- **Real 28-layer Qwen3-0.6B inference in userspace** — on-guest tokenizer,
  transformer, sampling, streamed replies through the desktop chat/terminal
  IPC path (QEMU acceptance gate; VirtualBox harness ready and previously
  accepted on a VBox host).
- **Networking** — real DNS → TCP → HTTP fetch from ring 3; TLS 1.3 client
  proven against published RFC test vectors.
- **Storage** — FAT16 with read/write/create/delete/rename; 64 KB-cluster
  volumes to ~3.9 GB.
- **Capability security** — per-path policy, kernel-enforced denial, audit
  records; the denial is proven from ring 3, not asserted by tests.
- **Local .SUTRA packages** — hash-verified install (nothing written on hash
  mismatch), Recycle-Bin-reversible removal, honest discovery tooling.
- **Negotiated display resolution** — the mode list comes from the hardware
  (write/readback verification), switchable live from Settings; over-max
  modes are refused, never half-applied.
- **Processes, SMP, IPC** — 4-vCPU discovery, block/resume IPC, zero-leak
  process lifecycle verified per-PID.

## Requirements

| Profile | Guest RAM | Use |
|---|---|---|
| Regression / tests | 256 MiB | `make test`, QEMU acceptance gates |
| Full-resident inference | 4096 MiB | the real model answering prompts |

Host: any x86_64 machine with `qemu-system-x86_64`, `mtools`, `nasm`, Python 3
(stdlib only), and `gcc` (a true `x86_64-elf` cross-toolchain is preferred for
releases — `make release` requires it). VirtualBox acceptance additionally
needs a host with `VBoxManage`. Measured inference timings and their honesty
caveats: `docs/architecture/sutra-os-architecture.md`.

## Build and test

```sh
make            # kernel.elf + all user payloads
make test       # full host suite (sanitizers on for security claims)
make iso        # bootable ISO
make run        # boot it under QEMU
make release    # strict reproducible-build validation (cross toolchain required)
```

A clean clone ships the model *manifest*, not the 1.2 GB weights; install the
package with `python3 scripts/fetch_model.py` (hash-pinned, fail-closed — see
`ai/model/README.md`).

## Documentation

- Architecture, hardware requirements, measured performance, known
  limitations: `docs/architecture/sutra-os-architecture.md`
- Contributing: `CONTRIBUTING.md`
- Third-party components and license compatibility: `THIRD-PARTY-NOTICES.md`
- Maintainer handoff (current state, next steps): `PROJECT_HANDOFF.md`

## Known limitations

Stated, not hidden: `web.*` AI tools are unimplemented (packages are
local-only); guest timer telemetry is unreliable for performance claims;
inference is sequential (SMP scaling unproven); VM-only — no bare-metal
support is claimed. Full list in the architecture document.

## Development method

SUTRA OS is developed **with AI coding assistants under continuous human
direction** — the owner authors the goals, architecture decisions, review
and testing; assistants write and verify code. The project treats this as a
disclosed method, not something to hide, and pairs it with the rule that
makes it trustworthy: **every capability claim is machine-verified by a gate
that builds from current source** (`make test`, `tests/integration/`), so the
evidence stands regardless of who — or what — typed the code. The commit
history reflects this honestly: human-owned work and AI-assistant sessions
(Copilot, Antigravity, and others) are labeled as they actually occurred;
see `.mailmap`.

## License

SUTRA OS is licensed under **GPL-3.0-or-later** — see `LICENSE`.
Third-party components (Limine, the Qwen3 model package) and their
compatibility analysis are recorded in `THIRD-PARTY-NOTICES.md`.
