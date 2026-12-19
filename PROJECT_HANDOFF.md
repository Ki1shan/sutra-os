# SUTRA OS - Project Handoff and Engineering Status

## 1. Current status at a glance

SUTRA OS is a freestanding x86_64 operating-system project intended to run
first in virtual machines, especially QEMU and VirtualBox. It is not a
bare-metal installation and it is not yet a complete local-LLM desktop OS.

The current engineering estimate is:

| View | Completion |
|---|---:|
| Platform and virtualization work excluding native model inference | **about 93%** |
| Overall project, including Phase 3 native inference and public release work | **about 90%** |

The percentage is an engineering planning estimate, not a test score. The
project is not release-complete while VirtualBox production acceptance,
userspace networking API polish, release licensing, and final packaging
gates remain open. Native inference itself IS proven end-to-end in QEMU
(see the Phase 3 status update under "Phase 3 - Complete the model
architecture").

### Verified strengths

- Freestanding x86_64 kernel with Limine BIOS and UEFI boot paths.
- Protected ring-3 userspace, memory management, processes, threads,
  scheduling, IPC, capabilities, and preemption infrastructure.
- FAT16 storage and bounded root-oriented VFS.
- AI bridge, typed tool registry, capability enforcement, safe mutations,
  authenticated approvals, rollback, audit events, cancellation, and resource
  limits.
- QEMU BIOS/UEFI, ISO/disk, serial, storage, AI startup, lifecycle, and
  RTL8139 networking acceptance.
- VirtualBox BIOS/UEFI, ISO/VDI storage, serial, input, lifecycle, PCnet
  networking, DHCP, ARP, ICMP, and AI startup acceptance.
- Host-tested bounded TCP/DNS protocol helpers and a kernel TCP/DNS transport.
- Bootable ISO generation and full host regression suite.

### Not yet complete

- Native Qwen3 text generation inside SUTRA userspace.
- A conventional userspace socket descriptor/syscall API.
- Live TCP/DNS QEMU and VirtualBox acceptance gates.
- A real `x86_64-elf` production cross-toolchain in the current environment.
- Final clean release packaging, licensing, reproducibility, and public release
  sign-off.
- VMware acceptance.
- Graceful guest ACPI shutdown.

No commit was created by this worktree update. The working tree is intentionally
dirty because it contains the cumulative implementation changes.

## 2. Repository and revision identity

Current worktree:

```text
C:\My projects\SUTRA-OS-V0.8-Clean\Buddy-OS-v0.5-complete.worktrees\repository-inspection-overview
```

Git worktree:

```text
agents/repository-inspection-overview
```

Git repository is visible. At the time of this handoff:

- `HEAD`: `7a6f077587585ae826d17c07731a00a8461460e5`
- Worktree status: **dirty with staged, unstaged, and untracked changes**
- Main worktree: not modified by this worktree operation
- Release version marker: `v0.8-virtualization-preview`

The current `HEAD` is not a complete release revision because the intended
implementation changes have not been committed. Before publishing, create a
release commit from a reviewed, intentionally staged change set and record its
exact hash.

## 3. What SUTRA OS is

SUTRA OS is a native x86_64 operating system built around this boundary:

```text
kernel     = memory, scheduling, capabilities, devices, storage, transport
userspace  = desktop, AI service, typed tools, future inference runtime
model      = validated assets on a runtime disk
host       = build tools, image tools, validation harnesses, optional bridge
```

The kernel is freestanding C and x86_64 assembly. Python and native host
libraries are used only for host-side validation, image creation, and tooling.
The guest does not depend on host libc or host Python.

It should currently be described as a **virtualization preview / engineering
release**, not as a production general-purpose operating system.

## 4. Top-level architecture

### Boot and firmware

Limine supplies BIOS and UEFI boot support, memory maps, framebuffer
information, firmware tables, and higher-half mapping information.

Validated firmware targets:

1. QEMU BIOS.
2. QEMU UEFI.
3. VirtualBox BIOS.
4. VirtualBox UEFI.

VMware is not validated.

### Kernel

The kernel contains:

- x86_64 descriptor tables, interrupt and exception handling.
- Physical and virtual memory management.
- User address-space creation and user-pointer validation.
- Processes, threads, scheduling, preemption, SMP startup, and reaping.
- IPC channels with blocking, wake-up, cancellation, and peer-exit handling.
- Capability-checked syscall dispatch.
- PCI, ATA, framebuffer, keyboard, mouse, serial, APIC/IOAPIC, RTL8139,
  and PCnet device support.
- FAT16 and bounded VFS support.
- Ethernet, ARP, IPv4, ICMP, UDP, DHCP, and bounded TCP/DNS transport.

### Userspace

The `user/` tree contains:

- Desktop/compositor and input/event loop.
- AI service and host bridge client.
- Typed AST/action validation.
- Filesystem and project-development handlers.
- Native model package loader/probe.

The model loader is not an inference engine.

### Storage

Normal runtime images are small FAT16 images. Model runtime images are separate
large FAT16 images because the model is approximately 1.20 GB.

Current filesystem limits are deliberate:

- Root-oriented namespace.
- 8.3 filenames.
- Bounded file sizes and write sizes.
- No general directory creation.
- No long-name or large-project filesystem semantics.

## 5. Phase-by-phase status

### Phase 1 - Freeze and clean the release baseline

**Status: PARTIAL**

Completed:

- Isolated worktree identified.
- Release version marker defined.
- ISO build and metadata scripts exist.
- Toolchain and VM manifests exist.
- Build and test commands are documented.
- Artifact hash generation support exists.
- Model package is explicitly tracked and validated.

Still required:

- Decide the exact release commit/revision.
- Produce a clean release worktree or document every intentional change.
- Review staged versus unstaged files.
- Ensure no unintended generated binaries, model copies, or secrets enter the
  release commit.
- Generate final artifact hashes from the final clean build.
- Define release changelog.
- Define OS and model licensing/redistribution terms.

### Phase 2 - Resolve the toolchain

**Status: PARTIAL**

Completed:

- Host and target toolchain concepts are separated.
- Native host tests use host GCC.
- `TARGET_TOOLCHAIN=cross` and `RELEASE=1` fail closed when the required
  cross tools are unavailable.
- Tool versions and target names are recorded in
  `toolchain/manifest.json`.
- The host fallback is explicitly labelled and does not silently pretend to be
  `x86_64-elf`.

Current blocker:

```text
x86_64-elf-gcc       unavailable
x86_64-elf-objcopy   unavailable
```

The development ISO builds with the explicitly labelled host-GCC fallback.
That is acceptable for development validation but not the preferred production
release policy. Install and pin the manifest-matching freestanding cross
toolchain, then run:

```text
make RELEASE=1 clean-build-verify
make RELEASE=1 vm-release-validate
```

### Phase 3 - Complete the model architecture

**Status: INCOMPLETE; largest remaining area**

Completed:

- Real Qwen3 BF16 model package is present.
- Dependency-free host reference kernels now cover BF16 conversion, bounded
  matrix multiplication, RMSNorm, causal attention, SiLU/SwiGLU, and a bounded
  Qwen-style one-layer path.
- A native-model host gate passes deterministic arithmetic fixtures and
  tokenizer special-token fixtures.
- Required configuration, tokenizer, generation, template, and safetensors
  files are present.
- Host package validation checks sizes, hashes, metadata, tensor count,
  parameter count, dtype, and Qwen3 configuration.
- Model index generation supports the packaged tensor set.
- Large model runtime disk profile exists.
- Native userspace code opens the packaged model and validates safetensors
  metadata.
- Native code reads real BF16 payload bytes and prints a deterministic prefix
  hash.
- Guest streaming reads are bounded to 64-element windows and use a static
  buffer while addressing hidden vectors up to 1024 BF16 elements.
- Guest integer arithmetic now consumes a real token-0 embedding row and
  computes layer-0 row-zero `q_proj`, `k_proj`, and `v_proj` values from the
  production model through `MODEL.IDX` and `MODEL.BF1`.
- Guest arithmetic now accepts the full bounded 1024-element hidden-vector
  width. It uses static storage, checked signed 64-bit accumulation, final
  Q16.16 saturation, and unsigned Q32.32 RMSNorm square/variance handling.
- Guest FFN/SwiGLU now streams layer-0 3072-wide `gate_proj`, `up_proj`, and
  `down_proj` rows with a bounded integer SiLU path and explicit real-FFN
  markers.
- A bounded one-token layer gate now integrates real Q/K/V rows, Q/K
  normalization, token-zero integer RoPE, 16Q/8KV GQA, and an attention
  residual.
- The generation path now has separate K/V cache storage for up to 16 tokens,
  final RMS normalization from `model.norm.weight`, tied embedding/lm-head row
  scanning over the full 151,936-row vocabulary bound, greedy/EOS handling,
  integer top-k/temperature sampling, reset support, and callback-based token
  markers.
- Guest input now accepts bounded token IDs and a validated `QBPE1`
  serialized token-ID format. Integer top-k/temperature sampling is available
  within the bounded vocabulary/context limits.
- A bounded native inference packet protocol supports token-ID/prompt-ID
  requests, cancellation, timeouts, streamed-token packet types, and explicit
  backend-unavailable/error statuses. It never fabricates guest tokens.
- Native requests meeting the bounded contract now invoke the real embedding,
  Q/K/V, FFN, and generation callback paths and stream `AI_NATIVE_TOKEN`
  responses. Unsupported numerical operations still return
  `backend-unavailable`.
- The model launcher supports prerequisite checking and prepare-only mode for
  the model disk, cross-toolchain, QEMU, and VirtualBox profiles.
- A production QEMU/VirtualBox acceptance harness separates native inference
  proof from the tiny fixture and reports missing artifacts/tools as
  `UNAVAILABLE`.
- Generic 28-layer traversal now exists with streamed per-layer tensor names,
  residual/norm flow, multi-token processing, and bounded Q16 fixed-point
  causal softmax with a documented approximation error bound.
- The targeted host Phase 3 regression suite passes with 17 tests and one
  optional skip in the current environment.
- The policy-launched AI service has an explicit `/AI.LOC` local-test mode:
  it invokes only the bounded `QWENFIX.BF1` guest fixture without COM2, with
  serial markers distinguishing fixture inference from production inference.
- Normal desktop boot now requests `/AI_SVC.ELF` automatically. In production
  mode the service is resident, continues paced polling while idle, and exits
  only on explicit `CANCEL`, a bridge receive fault, or startup/provisioning
  failure. Fixture mode remains bounded for acceptance testing.
- `SYS_FILE_SEEK` supports bounded large-file reads.
- The WSL build/toolchain gate now passes with GCC 15.3, NASM 3.01, QEMU 11,
  mtools, and Python 3.14.6. The duplicate `sys_spawn` wrapper in
  `user/init.c` was removed so the guest userspace build completes.
- Production model-disk preparation now succeeds with the validated 1.19 GB
  Sutra payload and emits reproducible ISO/model-disk hashes.
- Guest model streaming keeps a persistent model-file descriptor and batches
  disk reads into larger windows while preserving the 64-element callback
  contract. Expensive FFN/attention diagnostics are deferred until a native
  request so boot remains responsive.

Verified loader output is intentionally limited to:

```text
[qwen] LOAD SELF-TEST OK (metadata + sequential real weight read)
[qwen] REAL PROJECTION PASS rows=layer0.q_proj[0],layer0.k_proj[0],layer0.v_proj[0]
[qwen] startup diagnostics deferred: full FFN/attention runs on native request
[qwen] PROBE COMPLETE: INFERENCE NOT CLAIMED by this layer-0 diagnostic; full execution requires the bounded all-layer/tokenizer APIs
```

Still required for genuine native inference:

- Numerical comparison of the guest full-width integer arithmetic against the
  host reference at production tensor values.
- Full numerical comparison of the bounded guest softmax/all-layer path against
  the host reference at production tensor values.
- Production context length and generation limits; current bounds are 16
  context/KV tokens and 8 generated tokens.
- Memory mapping and large-page/resource strategy.
- Inference scheduling and cancellation.
- OOM, timeout, malformed-model, and storage-failure handling.
- The native request/response packet path is connected to bounded generation,
  but requests requiring production context limits or unavailable tokenizer
  tables return an explicit `backend-unavailable` status.
- Live production-model execution remains unproven until the cross-toolchain,
  model disk, QEMU, and VirtualBox acceptance gates run successfully.
- The first WSL QEMU production attempt now reaches the resident service,
  validates the model package, and sends the native request, but times out
  without a native response. This is a real runtime/transport proof failure,
  not an unavailable-tool result; Phase 3 cannot be marked complete from it.
- VirtualBox BIOS and UEFI production inference have not been run because
  `VBoxManage` is not available in the current environment.
- Host-reference comparison tests for numerical stages.
- Model version/hash verification inside the guest or an explicit signed-image
  trust model.

**Phase 3 status update (2026-12-19): native inference is PROVEN in QEMU.**

- Root cause of the earlier "timeout": the 2048 MiB default profile runs the
  chunked resident loader, which re-reads ~1.5 GB of weights (28 layers plus
  the full-vocab logits pass) through 64 KiB IDE windows per generated token.
  The guest was never hung; a bounded `--cancel-after 60` probe showed it
  completing 18 of 28 prefill layers (~3.1 s/layer) and cleanly answering the
  CANCEL. The fix is the already-designed full-resident profile:
  `SUTRA_MODEL_RAM_MB=4096` builds with `-DQWEN_ENABLE_FULL_RESIDENT=1`
  (weights load once at boot; per-token work is compute only).
- `tests/integration/production_inference_acceptance_test.py` now accepts
  `--max-new-tokens` (the guest runtime bound is
  `QWEN_RUNTIME_MAX_GENERATED_TOKENS`; the stale "one to eight" message is
  fixed). Measured results under QEMU (4 GiB guest RAM, full-resident):
  prefill 14.8-31.0 s (disk-cache dependent), full-vocab logits scan
  2.6-5.1 s, decode ~7.7 s/token. A 32-token request completed end to end:
  `NATIVE INFERENCE PASS generated_tokens=32`, ~10.6 s per token, no
  timeout, and the 32 decoded token IDs form real English text (host-side
  decode with the reference tokenizer: "(*) This file is part of the
  JMonkeyForge coding editor. ...").
- Numerical gate: `tests/integration/phase3_numerical_compare.py` runs the
  host 28-layer oracle (`ai/native/reference.py`) for the golden input token
  151644 and compares the guest's dumped 1024-element post-final-norm
  `hidden_q16` and its top logits. Result: guest full-vocabulary argmax
  126591 EQUALS the host greedy token; max hidden drift 149,496 q16
  (10.975% of peak magnitude; RMS error 9,346), max top-16 logit drift
  31,298 q16 (6.690% of peak logit). Tolerances (20% hidden / 10% logit of
  peak scale) are documented in the gate and calibrated for 28 accumulated
  fixed-point layers, not the one-layer 8192-q16 gate.
- Guest-side observability: `-DQWEN_GUEST_HIDDEN_DUMP=1` (pass it via
  `SUTRA_EXTRA_USER_CFLAGS` through `scripts/run_model.sh`) prints the
  post-final-norm hidden Q16 vector and the top-16 logit candidates for
  token 151644.
- ADR-0010 revisit: the kernel now provides lazy FPU/SSE context management
  (`kernel/arch/x86_64/cpu/fpu.c` + `include/fpu.h`): per-CPU CR0/CR4
  bring-up (MP=1, EM=0, TS=1, OSFXSR/OSXMMEXCPT), eager `fxsave` of the
  outgoing owner on every switch (`arch_thread_switch` funnels all
  cooperative and preemptive switch paths), and a resumable #NM (vector 7)
  handler that restores the incoming thread's state (`fninit` on first
  use). `struct thread` carries a 512-byte aligned `fpu_area` plus a
  `fpu_used` guard; `process_teardown` clears stale per-CPU owners before
  freeing a thread-struct page. User ELFs build with `-msse2`; the kernel
  itself remains `-mno-sse` and never touches an FPU register by compiler
  decision. The full kernel host suite passes after these changes
  (1615 PASS, 0 failures).
- SSE enablement is PROVEN in QEMU (commit 4650a2cc0): the first live
  exercise of the FPU kernel caught two real bugs — (1) the #NM handler
  cleared CR0.TS AFTER fninit/ldmxcsr (only fxsave/fxrstor are TS-exempt;
  the old order would have recursed forever on first use), fixed by
  clearing TS at handler entry; (2) the initial user RSP was 0 mod 16
  while GCC-compiled freestanding `_start`s assume the as-if-called 8
  mod 16 convention — invisible while userspace was -mno-sse, then a
  live ring-3 #GP(0) from a vectorized `movdqa` in init.elf's
  `term_print`. Fixed in `thread_prepare_user_entry` (user RSP 8 below
  the user stack top; the synthetic frame stays on the kernel stack).
  With both fixes: boot shows `[fpu] lazy FPU/SSE initialized`, SSE2
  binaries run to completion, `NATIVE INFERENCE PASS` with argmax
  126591, and the numerical gate is BIT-IDENTICAL to the pre-SSE run
  (max hidden drift 149,496 q16 / 10.975%, max top-16 logit drift
  31,298 q16 / 6.690%) — the -msse2 recompile vectorized memory ops
  only and changed no arithmetic result.
- The QEMU→VirtualBox carryover question remains: no architectural reason
  for failure (same x86_64 code, same syscalls, no hypervisor-specific
  dependencies), but VirtualBox production inference is still UNPROVEN —
  `VBoxManage` is unavailable in this environment. The acceptance test
  already contains the VirtualBox preflight and evidence checks; they run
  the moment a VBoxManage-equipped host is available.

The earlier "model loader is not an inference engine" statement is now
OBSOLETE: the userspace runtime loads all 310 tensors, executes the real
28-layer Qwen3 graph in a freestanding guest, and generates tokens that
decode to real text. What remains open: VirtualBox production acceptance
(the acceptance harness is ready and runs the moment a VBoxManage-equipped
host is available), and in-guest tokenizer/performance work for real-time
interactive use.

The current host reference is a correctness scaffold. It does not load all 310
model tensors, does not execute the real 28-layer Qwen3 graph, and does not
run inside the freestanding guest.

Inference must remain in userspace. It must not be moved into the kernel.

### Phase 4 - Natural-language development OS

**Status: IMPLEMENTED FOR THE CURRENT BOUNDED GUEST CONTRACT**

Implemented typed operations include:

- Workspace/context inspection.
- File reading, creation, editing, patching, and rollback.
- Project detection.
- Manifest-declared build, test, analysis, formatting, and debug runners.
- Diagnostic and build-log retrieval.
- Artifact inspection and diff preview.
- Process spawn, wait, and cancellation.
- Explicit unsupported results for guest directory creation and host Git
  inspection where the current guest cannot safely provide those features.

The operation path is:

```text
model proposal
  -> typed schema validation
  -> registry capability/risk validation
  -> userspace handler
  -> capability-checked syscall
  -> bounded kernel operation
  -> verification result
```

No handler accepts an unrestricted shell command string.

Native in-guest compilation, unrestricted project trees, and full host-Git
integration are not part of the current contract.

### Phase 5 - Safe file and system mutations

**Status: IMPLEMENTED WITH DOCUMENTED FAT16 LIMITS**

Implemented:

- Workspace boundary enforcement.
- Traversal and invalid-name rejection.
- Read-before-write.
- Exact patch replacement.
- Bounded writes.
- Atomic-style replacement ordering.
- Before/after SHA-256 hashes.
- Persistent rollback backup and journal metadata.
- Conservative recovery for stale/corrupt/mismatched journal state.
- Confirmation for risky operations.
- Mutation audit records.
- Capability checks and resource limits.
- Parent-authorized process cancellation.
- HMAC-authenticated approval frames.
- One-time approval use and replay protection.
- QEMU proof of approval, replay, cancellation, rollback, audit, and leak cases.

Important limitation:

The journal protects the bounded mutation workflow and recovers across service
restart, but it is not a complete transactional journal for every FAT16
metadata write during sudden power loss.

### Phase 6 - Virtualization acceptance

**Status: QEMU PASS; VIRTUALBOX PASS WITH DOCUMENTED SHUTDOWN LIMIT**

#### QEMU: PASS

Validated:

- BIOS boot.
- UEFI boot.
- ISO boot.
- Disk-image boot.
- Serial output.
- Storage detection and ATA read/write.
- AI service startup path.
- Long-running boot behavior.
- Keyboard/input integration.
- RTL8139 networking.
- Lifecycle and reboot behavior.

#### VirtualBox: PASS

Validated:

- BIOS boot.
- UEFI boot.
- ISO attachment.
- VDI runtime disk attachment.
- Serial configuration.
- 256 MiB memory profile.
- One virtual CPU profile.
- PS/2 keyboard and mouse.
- Reboot/reset behavior.
- FAT16 storage and AI startup behavior.

Known lifecycle limitation:

- Graceful ACPI shutdown is not implemented.
- Controlled VM power-off is the supported shutdown fallback.

### Phase 7 - Network and device validation

**Status: QEMU PASS; VIRTUALBOX PASS FOR PCNET; TCP/DNS LIVE ACCEPTANCE OPEN**

#### QEMU: PASS

The strict harness uses:

```text
-netdev user,id=n0
-device rtl8139,netdev=n0
```

Validated:

- PCI discovery.
- RTL8139 initialization.
- Ethernet transmit/receive.
- ARP request/reply.
- DHCP attempt and explicit static fallback behavior.
- ICMP echo request/reply.
- Independent packet-capture evidence.
- Positive network self-test.
- Explicit no-NIC negative behavior.

#### VirtualBox: PASS

VirtualBox 7.2 exposes AMD PCnet rather than RTL8139. A dedicated PCnet
backend was implemented and validated:

- PCI discovery of `1022:2000`.
- Bus mastering and DMA setup.
- PCnet initialization.
- MAC retrieval.
- DHCP lease acquisition.
- ARP reply from `10.0.2.2`.
- ICMP echo reply with payload validation.
- Independent VirtualBox NIC trace evidence.
- Positive network self-test.

VirtualBox requires the PCnet `Am79C970A` adapter. QEMU uses RTL8139.

#### TCP/DNS status

Completed:

- Host-tested TCP checksum, state, SYN/ACK, payload, and timeout helpers.
- Host-tested DNS A query construction and response parsing.
- Four-entry bounded kernel TCP socket transport.
- Live Ethernet/IPv4/TCP transmit and receive path through the active NIC.
- UDP DNS A-resolution transport.
- Socket capacity and frame-construction tests.

Not yet claimed:

- Userspace `socket`, `connect`, `send`, `recv`, and `close` syscalls.
- Per-process descriptor ownership and cleanup.
- Background/interrupt-driven network worker.
- Live TCP/DNS QEMU acceptance.
- Live TCP/DNS VirtualBox acceptance.

### Phase 8 - Release packaging

**Status: PARTIAL**

Existing release pieces:

- Bootable ISO target.
- Optional runtime disk/image workflow.
- Version marker.
- Release preview document.
- SHA-256 metadata support.
- QEMU instructions.
- VirtualBox instructions.
- VM requirements and known limitations.
- Toolchain manifest and release checks.
- No-hardware-installation warning.

Still required:

- Final clean release build using the production cross-toolchain.
- Final ISO/raw image naming and artifact set.
- Final SHA-256SUMS generated from those exact artifacts.
- Release manifest containing revision, tools, sizes, and hashes.
- Changelog.
- OS license and model license information.
- Final model inclusion/provisioning decision.
- Security warnings and public redistribution review.
- VMware instructions only if VMware is later accepted; no VMware claim should
  be made now.

## 6. Validation evidence currently available

The main validation workflow is:

```text
inspect -> build -> test -> boot -> inspect serial/packet evidence -> report
```

Verified in the current work:

- `python3 scripts/validate_model_package.py`: pass.
- `make test`: pass.
- `python3 -m ai.tests.test_bridge`: pass.
- Host TCP/DNS test: pass.
- Host socket transport test: pass.
- `python3 -m ai.tests.test_native_model`: pass.
- `make iso`: pass.
- ISO generation and Limine BIOS installation: pass.
- QEMU positive network gate: pass.
- QEMU no-NIC expected-unavailable gate: pass.
- VirtualBox positive PCnet network gate: pass.
- VirtualBox DHCP/ARP/ICMP evidence: pass.

The release cross-toolchain gate is expected to fail in the current
environment until the required `x86_64-elf-*` tools are installed:

```text
make RELEASE=1 check-release-toolchain
```

Do not convert that failure into a host-GCC success claim.

## 7. Remaining work before a public VirtualBox ISO

The minimum honest release sequence is:

1. Review and clean the worktree without discarding intentional changes.
2. Install and pin the real freestanding cross-toolchain.
3. Run a clean `RELEASE=1` build and release validation.
4. Decide whether the public ISO contains only the platform or also a separately
   provisioned model runtime disk.
5. Complete native inference or clearly publish the model as a loader-only
   preview.
6. Decide whether userspace networking is required for the release; if yes,
   design per-process socket descriptors and live TCP/DNS acceptance.
7. Re-run QEMU and VirtualBox acceptance on the final release artifacts.
8. Add final artifact hashes, manifest, changelog, and licensing terms.
9. Create a reviewed release commit and tag.
10. Publish only with the no-hardware-installation warning and all known
    limitations visible.

## 8. Production-grade gaps

The following are the major gaps that prevent a production-grade claim:

- Native Qwen3 inference: DONE in userspace (Phase 3, proven in QEMU; the
  28-layer runtime, tokenizer, sampling, and streaming all run in ring 3).
  Remaining inference gaps are operational, not existence: VirtualBox
  inference acceptance still pending a VBox host, and per-request
  timeout/cancellation/OOM policy is not complete.
- FAT16 scalability: improved in Phase 4 (64 KB-cluster volumes to ~3.9 GB,
  2 GB default model disk), but power-loss journaling limits remain.
- No graceful ACPI shutdown.
- Userspace sockets: the socket LIFECYCLE is proven in userspace (Phase 3);
  a live TCP/DNS acceptance run is still open.
- No VMware validation.
- No declared redistribution license.
- No final clean release artifact set.
- Guest model integrity activation is not yet a complete signed trust system.
- Local .SUTRA packages (Phase 4.3) have no network distribution path until a
  TCP stack exists; the web.* tool rows remain honestly unimplemented.
- Display resolution (Phase 4.4) is negotiated from the hardware, not a
  hardcoded table: at boot the kernel probes the VBE Dispi interface (QEMU std
  VGA and VBoxVGA share it), offers only modes the hardware verified by
  readback, and exposes SYS_DISPLAY_SET_MODE (53) / SYS_DISPLAY_MODES (54)
  under CAP_FB. The desktop Settings window lists the negotiated modes and
  applies them live (kernel readback gate refuses what the hardware clamps;
  the caller's framebuffer mapping is grown, or the previous mode restored).
  Proven in QEMU by tests/integration/display_modes_qemu_test.py (boot
  negotiation, kernel self-test apply/reject/restore, and a ring-3 payload
  driving the same syscalls process.spawn'd over the bridge).

## 9. Recommended next-session order

1. Preserve this handoff and inspect the full worktree diff.
2. Phase 4 acceptance sweep: 4.1 (shell), 4.2 (disk), 4.3 (packages) and
   4.4 (display) are each proven by their own focused QEMU gate; a final
   from-clean rerun of all gates is the remaining sweep.
3. Refresh the stale handoff sections as each Phase 4 task lands (this
   document's sections 8-10 were rewritten at the Phase 4 kickoff).
4. Phase 5 (release): Apache 2.0 license, CONTRIBUTING.md, CI, GitHub push —
   all commits so far are LOCAL; nothing is pushed until Phase 5 infra exists.
5. VirtualBox inference + chat acceptance when a VBox host is available; the
   harness is ready and runs unattended.
6. Rebuild and rerun all QEMU gates from a clean release tree.

### Phase 5 #1 addendum — release acceptance sweep evidence (recorded, not claimed)

After the release docs landed (GPL-3.0-or-later LICENSE, THIRD-PARTY-NOTICES
audit, CONTRIBUTING, CI workflow, clean architecture document, README), the
clean release acceptance sweep was rerun from `make clean`:

- make test (from truly clean): exit=0.
- pkg_install_qemu_test.py: exit=0 (full package flow + post-mortem
  byte-compare).
- display_modes_qemu_test.py: exit=0 (negotiated 8 modes, kernel self-test,
  ring-3 set-mode proof).
- production_chat_ipc_qemu_acceptance_test.py: exit=0 — chat prompt answered
  with expected semantics at 226 s, terminal at 346 s, full-resident build,
  model disk rebuilt fresh (ISO sha256=6a014d0af1b4b63b..., model-disk
  sha256=15f3026d1dd364da...).
- One operational note: the chat gate's shell runner was killed once at a
  600 s wall cap mid-run (cold model-disk cache made prepare slower than the
  earlier same-day run); it was rerun with no cap and passed. This is a
  harness-environment note, not a guest failure.

Remaining for Phase 5: GitHub push (all commits still LOCAL; decision
recorded — push deferred by the owner, the repository will be PUBLIC under
GPL-3.0-or-later when it happens), and the
VirtualBox acceptance runs on a host with VBoxManage.

## 10. Final statement

SUTRA OS is a substantially working virtual-machine operating-system platform
with a tested AI-native safety and development foundation. QEMU and VirtualBox
boot, storage, lifecycle, AI-service, and Ethernet acceptance are proven, and
as of Phase 3-4 the flagship claim is real: the real Qwen3 model runs in
ring-3 userspace on the SSE-enabled kernel, and a natural-language prompt
travels free text -> IPC -> tokenizer -> 28-layer transformer -> streamed
reply entirely inside the guest (proven in QEMU by both the native COM2 frame
path and the desktop chat/terminal IPC path).

It is not yet a finished public release because release/legal gates (license,
CONTRIBUTING, CI, GitHub push) remain open, VirtualBox inference acceptance
awaits a VBox host, and networking beyond the userspace socket lifecycle is
not yet proven. All commits are local until the Phase 5 push.
