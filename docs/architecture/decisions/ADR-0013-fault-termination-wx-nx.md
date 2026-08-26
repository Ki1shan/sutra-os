# ADR-0013: Fault-Driven Ring-3 Termination, W^X, and NX Enforcement (v0.4 Stage F-F)

## Status
Implemented, host-verified (**254/254 host checks, 0 failures** across 10
suites — `test_vmm` grew 49 → 66), and **VERIFIED IN REAL QEMU
(2026-08-26): four deliberately-illegal ring-3 accesses were each caught,
correctly classified by CR2 + #PF error code, and contained by terminating
only the faulting "process"; the kernel survived all four and went on to
pass the F-E cross-process IPC self-test and resume timer preemption.** See
"Real QEMU evidence" and "Verification status" below for the exact evidence
and its precise boundary (QEMU/TCG confirmed; VirtualBox / bare-metal /
KVM / long-duration still UNVERIFIED).

## Context
F-C…F-E proved a *well-behaved* ring-3 program can enter CPL 3, invoke
`sys_write`/`sys_exit` through the DPL-3 `int 0x80` gate, and return
cleanly, and that a message can cross a real process boundary. F-F is the
stage that must prove the boundary is a real **security barrier**: a
malicious or buggy ring-3 program must not be able to read or write kernel
memory, overwrite its own code, or execute its data — and, most
importantly, **when it tries, the kernel must survive.** The core F-F
requirement is that a bad userspace program is *terminated*, not that the
kernel *halts*.

That requirement directly collides with the v0.3/F-B page-fault handler,
whose only response to a fault it did not recognize was the
report-and-halt path (`report_fault_and_halt`). That was correct when it
was written: before ring 3 existed, *every* fault reaching CPL 0 was a
kernel bug, and halting loudly was the honest response. But an ordinary
invalid **ring-3** access is emphatically *not* a kernel bug — halting on
it would turn any userspace program into a trivial kernel denial-of-service
(execute one bad instruction, take down the machine), which is the exact
opposite of the separation guarantee F-F exists to establish.

## Decision
Four coordinated pieces, each a root-cause evolution of existing
infrastructure rather than a parallel mechanism:

### 1. Fault-driven termination via a shared long-jump (`ring3_terminate_from_fault`)
- `ring3_set_active(1)` / `ring3_set_active(0)` (`syscall.c`) bracket a
  ring-3 excursion. **While active**, a CPL-3 `#PF` (`PF_USER` set) that the
  VMM declines to service is converted by the vector-14 handler (`idt.c`)
  into a *controlled termination*: `syscall_handle_user_fault()` records the
  fault (CR2 / error code / RIP) and logs one clean line, and the handler
  then **calls** `ring3_terminate_from_fault()`. **Outside** an active
  excursion the flag is 0, so any stray user-flagged fault falls straight
  through to the unchanged `report_fault_and_halt` — recovery is *opt-in and
  gated*, so an unexpected fault is exactly as loud and fatal as before
  (rule 7 root-cause fix, **not** a weakening of rule 1). This is precisely
  parallel to F-B's decision that demand faults are recoverable *only* when
  the VMM explicitly owns them.
- `ring3_terminate_from_fault` (`ring3_switch.asm`) is the shared "longjmp"
  half of `ring3_enter`'s setjmp/longjmp pair, reached **two** ways and
  correct for both because in both the CPU left `ds/es/fs/gs` holding the
  *user* data selector (it reloads neither on the ring 3 → 0 crossing,
  whether via `int 0x80` **or** via an exception):
  1. `syscall_entry` **jumps** to it when `syscall_dispatch` returns
     `SYSCALL_TERMINATE` (the program called `sys_exit`); and
  2. the `#PF` handler **calls** it for an unserviceable ring-3 fault (F-F).
     The pushed return address is simply discarded — `rsp` is reloaded from
     `g_r3` before the `ret`, so it never returns to the handler. The
     abandoned exception frame on the RSP0 stack is harmless: that stack is
     reused from its top on the next ring entry.
  Either way it restores the kernel data segments, the callee-saved
  registers, and the caller's `rsp` from `g_r3`, then `ret`s — so
  `ring3_enter` appears to return normally to its C caller, exactly the
  return discipline F-C proved.

### 2. W^X for the user code page
- The code page is mapped `PRESENT|WRITE|USER` **only** long enough to load
  the program into it — through the *validated* `copy_to_user()` path (F-D),
  which both installs the bytes and re-exercises the user-copy validator
  against the live page tables every boot.
- It is then **re-sealed** to `PRESENT|USER` (read-only, still executable)
  by a new **non-creating** `vmm_protect()` walk that rewrites only the leaf
  flags, preserving the frame. Result: **X ∧ ¬W** — a ring-3 write to the
  code page now faults (separation case D).
- The stack page is mapped `PRESENT|WRITE|USER|NX`: **W ∧ ¬X** — a ring-3
  instruction fetch from it faults (separation case C).
- Neither user page is ever simultaneously writable and executable. This is
  the hardening F-C/F-D explicitly deferred ("the stub page is mapped
  writable so the kernel can copy the stub in — deferred to the F-F
  hardening pass").

### 3. NX enablement — probed, not assumed; idempotent, and honestly logged
- `vmm_enable_nx()` (`vmm.c`, called by `vmm_init()` after it adopts CR3)
  **probes `CPUID.80000001h:EDX[20]`** before touching EFER — writing
  `EFER.NXE` on a part without NX would `#GP`, and F-F must not fault at boot
  on hypothetical hardware. It then reads `IA32_EFER`; **if `NXE` is already
  set it logs that and returns** (idempotent), otherwise it sets `NXE` and
  logs the before/after value.
- **Honest correction to an earlier working assumption.** An earlier design
  note assumed Limine left `EFER.NXE` clear. The real boot shows otherwise:
  `[vmm] EFER before NX-enable = 0x0000000000000d00 (NXE already set)` —
  `0x0d00` = LME(8) | LMA(10) | **NXE(11)**, i.e. **Limine had already
  enabled NX**, so `vmm_enable_nx()` was a no-op-with-evidence on this boot.
  This does *not* weaken the result: NX enforcement is proven **empirically**
  by separation case C regardless of *who* set `NXE`, because the load-bearing
  fact is that the **stack PTE carries bit 63 (`VMM_NX`)** — set by the
  kernel itself in `map_user_page()`'s flag set — and the fetch from it faults
  with `PF_INSTR` set. The code detecting and reporting the real EFER state,
  rather than the doc asserting an assumed one, is the point of rule 8.

### 4. Confused-deputy guard (F-D) carried forward
`sys_write`'s user buffer, and every `copy_to_user`/`copy_from_user`, are
validated **per page** as `PRESENT ∧ USER` (the writable variant additionally
`WRITE`) before a `volatile` byte copy; the kernel never dereferences a raw
ring-3 pointer. F-F adds `copy_from_user`/`vmm_range_user_writable` as the
write-direction siblings of F-D's `vmm_range_user_accessible`, and the
program install path routes through them, so the validator is exercised on
every boot rather than only in the negative tests.

### 5. A four-case negative test with exact CR2 + error-code assertions
`usermode_separation_selftest()` runs four position-/address-independent
payloads (`ring3_switch.asm`), each installed under the *same* W^X layout as
the legit program and each performing exactly **one** forbidden access.
`run_separation_case()` asserts, from state the fault path recorded (the
payload cannot fake any of it — the CPU pushes CR2 and the error code):
a controlled fault was taken; **CR2 is exactly the poked address**; every
`require_bits` #PF bit is set and no `forbid_bits` bit is (the fault is the
*right kind*: read vs write vs fetch, present-protection, user-mode); and
`sys_exit` was **not** reached (the process died by fault, not by a clean
exit). A fault of the *wrong* kind therefore **fails** the test rather than
passing by accident.

| Case | Illegal access | Expect CR2 | Require | Forbid | Observed `err` |
|---|---|---|---|---|---|
| **B** | ring-3 **read** of supervisor kernel memory | `KERNEL_VMA` | `PRESENT`,`USER` | `WRITE`,`INSTR` | `0x05` `[Ur-P]` |
| **C** | ring-3 **fetch** from the NX user stack | `RING3_STACK_VA` | `PRESENT`,`USER`,`INSTR` | `WRITE` | `0x15` `[UrIP]` |
| **D** | ring-3 **write** to the RO (W^X) code page | `RING3_STUB_VA` | `PRESENT`,`USER`,`WRITE` | `INSTR` | `0x07` `[UW-P]` |
| **E** | ring-3 **write** to supervisor kernel memory | `KERNEL_VMA` | `PRESENT`,`USER`,`WRITE` | `INSTR` | `0x07` `[UW-P]` |

Case E is the literal complement of case B: same CR2, but the error code now
additionally carries `W`. **B + E together** are the direct, hardware-level
evidence for acceptance item 3 — "userspace cannot **write** protected kernel
memory" — proving ring 3 is denied *both* read and write to kernel memory,
rather than proving it only transitively. (This closed a rigor gap: the
original three cases covered item 3 only indirectly.)

## Real QEMU evidence (2026-08-26)
Headless boot, `-accel tcg`, `-serial file:… -d int -D … -no-reboot
-no-shutdown -m 256M`, bounded ~30 s. Built with host `gcc`/`ld` as the
freestanding toolchain (the standing ADR-0004 deviation; no `x86_64-elf-gcc`
in this environment).

**The self-test verdict (serial), all four cases:**
```
[usermode] ===== F-F kernel/user separation self-test =====
[usermode] controlled ring-3 fault: CR2=0xffffffff80000000 err=0x…005 [Ur-P] RIP=0x400007 -> terminating faulting process; kernel continues   (B) => PASS
[usermode] controlled ring-3 fault: CR2=0x0000000000401000 err=0x…015 [UrIP] RIP=0x401000 -> terminating faulting process; kernel continues   (C) => PASS
[usermode] controlled ring-3 fault: CR2=0x0000000000400000 err=0x…007 [UW-P] RIP=0x400005 -> terminating faulting process; kernel continues   (D) => PASS
[usermode] controlled ring-3 fault: CR2=0xffffffff80000000 err=0x…007 [UW-P] RIP=0x400007 -> terminating faulting process; kernel continues   (E) => PASS
[usermode] separation self-test tally: 4 / 4 cases PASSED — kernel survived every illegal ring-3 access
```

**Interrupt trace (`-d int`), the unfakeable half:**
- **Exactly `5× v=0e` (#PF):** one at **`cpl=0`** (the single F-B demand
  fault, `CR2=0xffffff0000000000`) plus **four at `cpl=3`** whose CPU-logged
  `CR2`/`e=` match the serial byte-for-byte:
  `e=0005`/CR2=`…80000000` (B), `e=0015`/CR2=`0x401000` (C),
  `e=0007`/CR2=`0x400000` (D), `e=0007`/CR2=`…80000000` (E). Each frame
  shows `IP=0023:…` (user CS, RPL 3) and `SP=001b:…` (user SS) — the CPU's
  own attestation these faults were taken **in ring 3**.
- **`0× v=0d` (#GP), `0× v=08` (#DF)**, no triple-fault / reset marker — the
  four faults were contained, not escalated.
- **`2928× v=20`** (timer IRQ0) — the timer kept firing throughout.

**The kernel survived — measured by what ran *after* the four faults:**
- **F-E IPC self-test PASSED** *after* the separation test: a receiver
  blocked on an empty channel, a sender in a **different process** delivered
  a 34-byte message, and the receiver woke and read it intact — the kernel
  was fully alive and its scheduler + cross-process IPC still worked
  (acceptance items 8–10).
- The **preemption demo** then interleaved thread ids (`…33223322…`) — timer
  preemption survived (item 11).

**Regression + build (rules 2, 3, 8):**
- Full pre-F-F chain reproduced unchanged: `[pmm-smoke] PASS`, VMM phase-1
  `MATCH` + phase-2 on-demand `#PF` recovery, F-D ring-3 round trip
  (`hello from ring 3 via sys_write`, `sys_write` 32 == `sys_exit` 32). No
  `FAIL` anywhere in the serial log (items 12–16).
- **Host suite: 254/254 checks, 0 failures** across 10 suites (`test_pmm` 31,
  `test_scheduler` 35, `test_thread_pmm` 31, `test_context_switch_host` 1,
  `test_scheduler_integration` 3, `test_preempt_frame` 11, `test_timer_preempt`
  17, `test_gdt` 20, **`test_vmm` 66** — +17 new: NX/`VMM_NX` bit-63 layout
  and `vmm_leaf_ok` permission-mask checks, `test_ipc` 39). These are **real**
  tests for real pure logic (rule 3): the NX bit occupies PTE bit 63,
  `vmm_make_entry` carries/omits it correctly, and `vmm_leaf_ok` accepts/rejects
  the exact `PRESENT|USER[|WRITE]` combinations the copy validators depend on.
- Clean freestanding build via `CC=gcc LD=gcc`, **0 warnings** (only the
  benign `.note.gnu.build-id` note). `nm build/kernel.elf`: **no undefined
  symbols and no implicit `memcpy`/`memset`** (the `volatile` copy loops
  defeated `-O2` lowering, same hazard/fix as F-B's zero-fill), and all F-F
  symbols present (`vmm_enable_nx`, `vmm_protect`, `vmm_range_user_writable`,
  `copy_from_user`, `copy_to_user`, `usermode_separation_selftest`,
  `syscall_handle_user_fault`, `ring3_terminate_from_fault`, and the four
  `up_bad_*` payloads). `kernel.elf` = **147,384 bytes** (was 127,464 at F-E);
  `buddy-os.iso` = **4,411,392 bytes** (was 4,392,960).

**Mapping to the 16-item F-F acceptance test — all evidenced:** (1) F-D legit
ring-3 read of its user buffer; (2) 2× `v=80` syscalls from CPL 3; (3) case E
(+ B); (4) case C; (5–7) all four = controlled `#PF`, CR2 matches, process
terminated via `ring3_terminate_from_fault`; (8) IPC PASS afterwards;
(9,11) 2928 timer ticks + post-fault interleaving; (10) cross-process IPC
PASS; (12) full host suite + F-A…F-E serial all pass; (13) `v=0d`=0;
(14) `v=08`=0; (15) no triple-fault/reset marker; (16) no uncontrolled halt —
the kernel ran through to the forever preemption demo.

## Verification status
**Verified in real QEMU/TCG (2026-08-26):** the entire chain above — the four
contained ring-3 faults, the exact CR2/error-code classification, the
post-fault IPC + preemption survival, and the clean interrupt trace.

**STILL NOT verified (honest remaining boundary):**
- **VirtualBox / bare-metal / KVM** — never run there; QEMU success does not
  transitively prove them (same standing boundary as F-A…F-E and ADR-0012).
- **Long-duration stability** — proven across one bounded boot, not hours.
- **Reentrant / per-thread ring-3 fault handling and ring-3 *under
  preemption*** — F-F keeps the F-D single-shot excursion model (one `g_r3`
  slot, interrupts masked): the separation tests run before the demo's `sti`.
  A reentrant syscall/fault path and a real per-process address-space teardown
  are deferred to the v0.5 process model.

Per project policy each item above is marked UNVERIFIED rather than assumed.
F-F's core requirement — *a bad userspace program is terminated and the
kernel survives* — IS met and verified in QEMU; the boundary above is what
"verified in QEMU" specifically does and does not cover.

## Alternatives considered
- **Global-halt on any ring-3 fault (the v0.3 behavior):** rejected — it
  makes userspace a one-instruction kernel-DoS vector and directly defeats the
  F-F objective. The gated `ring3_set_active` design preserves loud-and-fatal
  behavior for genuinely unexpected (non-excursion) faults while containing
  ordinary invalid ring-3 accesses.
- **Per-process page tables + full address-space teardown on fault:** the
  correct long-term model and the natural home for reentrant handling, but
  substantially more infrastructure than F-F's "terminate the single active
  excursion" requirement — deferred to the v0.5 process model, not faked here.
- **Skipping W^X (map the code page RWX):** rejected — it would leave
  acceptance item 4 / case D unprovable and bakes in a classic exploit
  primitive (writable+executable user memory). W^X costs exactly one
  `vmm_protect()` call here, so there is no reason to defer it.
- **Assuming or force-setting `EFER.NXE`:** rejected in favor of a CPUID probe +
  idempotent set + honest logging of the observed state — which is what
  surfaced that Limine had already enabled NXE (see Decision §3).
