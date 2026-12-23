# SUTRA OS

SUTRA OS is a from-scratch x86_64 operating system — freestanding C and
assembly, no libc in kernel or payloads — whose userspace runs its own AI
inference. The model executes **in ring 3, never in the kernel**; AI-originated
actions cross a typed registry, a capability check, and an audit log before
they can touch the system, and mutating tools require operator approval.

## Watch it run

https://github.com/user-attachments/assets/d244e073-8a0a-4063-ade7-752c816dd4f5

*One real take, captured from the QEMU framebuffer (no mockups): the Chats
panel answers `what is 2+2?` with `2+2 is 4.`, then `sutra-shell` receives
`create /HOME/Desktop/HELLO.PY with print("hello world")`. The ring-3 model
proposes `fs.write|/HOME/Desktop/HELLO.PY|print("hello world")`; a real
hardware-mouse click on **Yes** approves it, the write is verified by re-read,
and a plain-English request — `show me whats there in that hello.py file` —
reads the file straight back from the VFS (no shell syntax needed). Long
inference waits are burned in as labelled timelapses (×6 / ×5 / ×48); typing,
the approval click, and the answers are real time.*

The full pipeline is external and unfakeable — typed bytes → emulated 8042 →
kernel → focused-window dispatch → IPC frame → ring-3 inference → streamed
reply frames → rendered pixels, with the service logging the exact prompt and
the generated-token count to its own serial output.

## First boot

![SUTRA OS desktop on first boot](docs/screenshots/desktop-first-boot.png)

*First load, real framebuffer capture (no mockup): the desktop with
`sutra-shell` and the Chats panel sharing one AI service over IPC, the
procedurally generated wallpaper, and the top bar with live status.*

**About the two messages in this capture** — they are not a contradiction,
they are the honesty feature working:

- The terminal says *"guest AI service started; Chat + Terminal share IPC"*:
  the service **process** was spawned and the IPC channel is bound — the
  plumbing is live ("IPC online" in both title bars).
- The Chats panel says *"AI service could not start: the approval key and
  model package are not present"*: when the service looked for the two things
  it **requires to infer** — the operator approval key (`AI_KEY.BIN`) and the
  model package — it found neither on this boot (deliberately: this is a
  model-less first boot) and **said so plainly** instead of pretending.

A boot without the model package is a valid SUTRA boot: the desktop, shell,
filesystem, and networking all work, and the AI surfaces tell you exactly
what is missing. Nothing half-pretends.

## Why this exists

SUTRA OS challenges four defaults of the current system:

- **The POSIX entry fee.** Every mainstream OS assumes you first learn a
  command vocabulary — `ls -la`, `chmod 755`, `netstat -tlnp`. SUTRA's
  terminal speaks **natural language first**: type what you want in plain
  English and the model answers; real shell commands still work, but they are
  the fallback, not the ticket.
- **AI as a cloud subscription.** Here the model ships *with the OS*, runs on
  your machine in user space, and works offline. No account, no API key, no
  telemetry. The AI is part of the system — the way a printer driver is.
- **Autonomous action without consent.** The model can *propose* mutating
  actions (install a package, delete a file), but nothing executes until a
  human approves — and that approval is HMAC-signed on the IPC wire. The most
  dangerous moment in agentic computing still requires your key.
- **The "OS = Linux with a new wallpaper" shortcut.** This is a new kernel:
  own bootloader configuration, scheduler, IPC, VFS, network stack, and TLS
  1.3 implementation. Few projects do this anymore, and it is why the source
  is worth reading.

And one honest counterpoint up front: **SUTRA OS does not kill POSIX, and
does not claim to.** It is a working alternative surface — slower, smaller,
and younger — whose architecture points at where the interaction could go.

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

## How it works

```
┌─────────────────────────────────────────────────────────┐
│  RING 3 (userspace)                                     │
│                                                         │
│   Terminal ─┐                                           │
│             ├─► ai_send_prompt() ──► CH_AI_REQ channel   │
│   Chat panel┘            (same IPC, same encoder)        │
│                          │                              │
│                          ▼                              │
│                   /AI_SVC.ELF (a normal process!)       │
│                          │                              │
│        tokenizer ─► 28 transformer layers ─► tokens     │
│        (SSE-accelerated math; ~1.2 GB of weights        │
│         consumed as DATA — the kernel doesn't care)     │
│                          │                              │
│                          ▼                              │
│   CH_AI_RES channel ◄── streamed reply frames           │
│                          │                              │
│   "working 47s" badge ◄──┤ non-blocking drain: desktop   │
│   120s "still working" ──┘ stays alive the whole time    │
│                                                         │
│   mutating action? → approval modal → HMAC YES → run    │
├─────────────────────────────────────────────────────────┤
│  RING 0 (kernel) — IPC channels, capabilities, VFS,     │
│  scheduler, TCP/IP, display. ZERO model awareness.      │
└─────────────────────────────────────────────────────────┘
```

The model is **data, not code**: the kernel has no AI awareness. Inference is
just another userspace process over IPC channels — a crashed model cannot take
the OS down, and the capability system polices what every process may touch.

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

### What the first boot is like

With a workspace disk authored (`tests/integration/make_fat_image.py`), the
desktop loads the wallpaper, top bar, and the Terminal + Chats pair sharing
one AI service. With the model package installed, prompts stream real replies
(see `scripts/run_model.sh`); without it, the AI surfaces say so plainly.

## Performance honesty

Stated numbers, not marketing: under QEMU TCG (software emulation), decode is
roughly **13 seconds per token**; a chat reply lands in minutes. On VirtualBox
with 4 vCPUs, replies arrive in ~2–3 minutes. The profile is measured (MLP
≈ 59%, QKV ≈ 29% of prefill) and SIMD optimization is the known next lever.
This is a *working* conversational OS, not a fast one — yet.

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
