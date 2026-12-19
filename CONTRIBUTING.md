# Contributing to SUTRA OS

Thank you for looking at SUTRA. This document explains how the project is
actually built and tested — the rules here are descriptive first, prescriptive
second: they describe what the maintainers already do, so that your change
fits rather than fights.

## What SUTRA is

A from-scratch x86_64 operating system in freestanding C and assembly, with a
userspace AI runtime: the model runs **in ring 3**, never in the kernel. Two
constraints are absolute:

1. **Inference stays in userspace.** A patch that moves model execution into
   the kernel will be rejected regardless of how well it works.
2. **Honest verification.** Every feature claim is backed by a gate that
   builds from current source and runs against the real OS. A claim without a
   gate is treated as unproven, no matter how confident the commit message is.

## Repository layout

```
kernel/       freestanding kernel (arch/, core/, drivers/, fs/, mm/, net/, proc/, security/, ipc/)
user/         ring-3 payloads (INIT, desktop, AI service, inference runtime, test payloads)
ai/           host-side reference tooling (tokenizer, schema, prompt, runtime)
boot/limine/  Limine bootloader config + vendored binaries (see THIRD-PARTY-NOTICES.md)
docs/         architecture documents and ADRs
scripts/      build, provisioning and asset-generation tooling (Python stdlib only)
tests/
  kernel/     host-compiled kernel-side tests (sanitizers ON for security claims)
  host/       host-only proofs (e.g. crypto against RFC test vectors)
  integration/ QEMU acceptance gates and image provisioning
Makefile      everything: `make`, `make test`, `make iso`, `make run`, `make fat`
```

## Building

The kernel is freestanding. A true cross-compiler is preferred; a host gcc
fallback builds and runs gates (the Makefile warns when it falls back).
Toolchain setup lives in `scripts/build_toolchain.sh`; `make check-target-toolchain`
tells you what will be used before you build.

```sh
make            # kernel.elf + all user payloads
make test       # the host test suite (sanitizers on for security claims)
make iso        # the bootable ISO
make run        # boot it under QEMU
```

Important: `make clean` removes `build/` **and** `user/*.elf` — a clean tree
rebuilds everything from source, including the FAT16 fixtures. If your change
adds a step that consumes a generated file, add that file as a Makefile
prerequisite (this exact miss shipped once; see the Phase 4 sweep commit).

## The testing rules (read before opening a PR)

- **`make test` must pass.** Security-relevant claims compile with
  `-fsanitize=address,undefined`.
- **QEMU gates run solo.** Concurrent host jobs during a QEMU run have been
  observed to slow the VM ~7x and produce false failures. Run one VM gate at
  a time.
- **Gates prove the real thing.** `tests/integration/*_qemu_test.py` boots the
  actual kernel, drives the actual bridge wire protocol, and — where a claim is
  about persistent state — reads the disk back with an *external* FAT stack
  (mtools) after the VM is dead, so the guest cannot influence the check.
- **Every new feature adds a gate.** If you implement a feature without a
  gate, the review question is not "does it work" but "how would we ever know".

## WSL / Windows specifics

Development on Windows happens through WSL. Quoting is fragile: put compound
WSL logic in a `.sh` file and run `wsl bash /path/to/script.sh` rather than
inline `-c` one-liners. Line endings are normalized: the repo sets
`core.autocrlf=true` locally, committed blobs are LF.

## Commit discipline

- One commit = one coherent change, with the gate evidence in the message.
- Commit messages state what was proven, what was not, and any bugs found
  along the way — including bugs that predate the change. Readers should be
  able to reconstruct the proof without rerunning it.
- If a known-stale test is knowingly skipped, say so in the commit; do not
  quietly edit it to pass.

## Code style

- Freestanding C11, no libc in kernel or payloads. Everything needed is
  hand-implemented and visible in the tree.
- Comments explain *why*, especially for constraints that look odd but exist
  for a reason (ABI asymmetries, hypervisor quirks, hardware readback gates).
- Honest naming: an unimplemented thing is named unimplemented, never
  "placeholder" or "soon".

## Licensing

- Your contributions are licensed GPL-3.0-or-later, same as the project
  (see LICENSE).
- Adding third-party code requires a row in THIRD-PARTY-NOTICES.md and a
  GPL-3.0 compatibility check first. Apache-2.0, MIT, BSD-2/3-Clause are
  fine; GPL-incompatible licenses are not, regardless of convenience.

## Questions

Open an issue describing what you want to change and what evidence would
count as proof. Small, well-evidenced changes beat large speculative ones.
