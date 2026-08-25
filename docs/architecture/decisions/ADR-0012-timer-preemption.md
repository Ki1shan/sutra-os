# ADR-0012: Timer-Driven Preemptive Scheduling (v0.3 Stage F)

## Status
Implemented, extensively host-verified (126/126 tests, real execution).
**NOT verified on real hardware — cannot be, in this environment.** See
"Verification status" below before treating any part of the mechanism
below as proven beyond arithmetic/logic correctness.

## Context
Stage D (ADR: cooperative scheduling) built `context_switch()` — a
minimal, `ret`-based mechanism saving only the 7 System V AMD64
callee-saved registers, valid ONLY at a controlled `call` boundary
(a voluntary `scheduler_yield()`). Stage F needed real preemption: a
hardware timer interrupt forcing a switch at an *arbitrary* point in a
thread's execution, where any register — not just callee-saved ones —
could be live. Reusing `cpu_context`/`context_switch()` for this would
be incorrect: an asynchronous interrupt has no ABI-guaranteed "caller
already spilled what it needs" property the cooperative mechanism relies
on.

## Decision
Build a genuinely **separate** representation and switch mechanism,
never sharing storage or logic with the cooperative one:

- `struct preempt_frame` (`kernel/arch/x86_64/cpu/preempt.h`) — all 15
  general-purpose registers + RIP + CS + RFLAGS (144 bytes), matching
  exactly what `timer_isr.asm`'s push sequence produces on the
  interrupted thread's own stack.
- `struct thread` gained one new field, `preempt_rsp` — deliberately
  separate from `context.rsp` (the cooperative field). Verified via a
  dedicated host test (`test_preempt_frame.c`) that preparing a
  preemptive frame never touches `context.rsp`, and vice versa.
- `thread_prepare_preemptive_entry()` — the preemptive analogue of
  Stage C's `thread_prepare_entry()`: synthesizes a full frame at
  thread-creation time so every thread is preemptively switchable from
  creation, with no "first entry is a special case" asymmetry.
- `timer_isr.asm` — hand-written NASM, NOT `__attribute__((interrupt))`.
  Stage E verified that attribute generates correct code for resuming
  the *same* interrupted context (real `objdump` evidence), but it has
  no mechanism for swapping in a *different* thread's saved state before
  its compiler-generated epilogue runs — only hand-written assembly can
  do that, which is exactly this file's job and nothing more.
- `timer_preempt_decide_core()` — the pure decision logic, deliberately
  split from `timer_preempt_decide()` (which adds the real
  `timer_tick()`/`pic_send_eoi()` hardware side effects) specifically so
  the decision logic itself is host-testable without privileged port
  I/O — same pattern used throughout this project (e.g. PMM's
  zero-hardware-dependency design, ADR-0008).
- Reuses `scheduler_pick_next()` **completely unchanged** — verified by
  inspection that it never touches `context` or `preempt_rsp`, only pure
  ready-queue/state bookkeeping, so the exact same round-robin decision
  logic correctly serves both switch mechanisms without duplication.

## A precise alignment bug caught before it shipped
`struct preempt_frame` is 144 bytes — a multiple of 16. The first
implementation placed the frame at a 16-byte-aligned boundary (matching
`thread_init()`'s existing raw-stack-top convention), which would have
left a resumed thread's RSP 16-aligned after full unwind — **wrong**:
the ABI requires RSP to be 8-mod-16 at a function's entry (what a real
`call` leaves behind). Caught by explicit `offsetof`/`sizeof` compilation
(not assumed) before writing the bootstrap logic, and fixed by
subtracting 8 from the frame's high boundary before placement. Verified
via `test_preempt_frame.c`'s `post_iretq_rsp % 16 == 8` check — real,
executed, not asserted.

## Deliberate scope limitation: cooperative and preemptive mechanisms are never mixed on the same threads within one scenario
`test_scheduler_integration.c` (Stage D) exercises cooperative switching
only. The Stage F runtime demo (`run_preemption_demo()`,
`kernel_main.c`) exercises preemptive switching only, on separate
threads that never call `scheduler_yield()`. A thread preempted *while
mid-flight inside a cooperative `context_switch()` call* — or a thread
whose cooperative and preemptive resume points needed to interoperate —
is explicitly out of scope for v0.3. This is not an oversight: correctly
unifying both (the way, e.g., xv6 does via a full trap-based design) is
substantially more infrastructure than "the minimum required
timer-preemption mechanism" this stage asked for, and mixing them
without that infrastructure is a well-known source of extremely subtle
kernel bugs. If a future milestone needs both mechanisms active
simultaneously on the same threads, that unification is real, separate
design work — not a small extension of what's here.

## Real QEMU evidence, first run (2026-08-22, user-provided screenshot)

Boot, PMM, IDT load, and CS-selector fix all confirmed working on real
hardware: `[idt] runtime CS selector: 0x28` — genuinely different from
the old hardcoded `0x08`, proving that fix was load-bearing, not
theoretical. (Also caught a cosmetic bug in this same log: the CS line
printed `0x0x...` — `serial_write_hex64()` already prepends `0x`
internally; the call site's own extra literal `"0x"` was redundant.
Fixed alongside the real work below.)

The preemption demo starts, then immediately: `[idt] unhandled CPU
exception (with error code) — halting`. At that point the exception
handler had no way to report which of the ~10 error-code vectors had
actually fired, or any frame detail — Stage E's original "one fixed
line, no per-vector detail" design (deliberately minimal, matching
ADR-0011's anti-forensic-scope-creep stance) was correct for its
original purpose, but insufficient for diagnosing a real, specific
fault. Rebuilt around 32 individually-named, macro-generated handlers
(one per vector, each supplying its own vector number to a shared
reporter — verified via real disassembly that e.g. `exception_handler_14`
genuinely passes `0xe` as its first argument, not a guess) reporting
vector name, error code, RIP, CS, RFLAGS, interrupted RSP, and — for a
Page Fault specifically — CR2. This is being treated as a permanent
improvement, not temporary forensic scaffolding (ADR-0011's distinction
still applies): real per-vector fault diagnosis has ongoing value for
any future kernel work that touches interrupts, not just this one bug.

Also found and removed, while implementing this: a second, separate
`exception_vector_has_error_code()` function that had become disconnected
from the 32 macro invocations doing the actual per-vector classification
— exactly the "two sources of truth that can silently drift apart"
problem this ADR's CS fix addressed earlier. Removed rather than kept
in sync by hand, same resolution as before.

**Still not diagnosed: which specific vector, at which RIP, is actually
firing.** That requires the next real QEMU run with this diagnostic
build.

## Verification status

**Real, executed evidence (this environment):**
- `test_preempt_frame.c` (8/8) — frame field correctness, exact
  alignment arithmetic.
- `test_timer_preempt.c` (17/17) — `timer_preempt_decide_core()`'s
  round-robin correctness across a simulated multi-tick sequence,
  including the critical case of a thread's real captured state
  correctly surviving multiple preemption cycles (not just one).
- Freestanding compilation of all 12 kernel `.c` files, zero warnings.
- `objdump`-verified zero SSE/MMX instructions across every kernel
  object file, including the newly-added ones.
- Zero object-path collisions in the real link command (`make -n all`,
  parsed programmatically) — `timer_isr.asm` and `timer_preempt.c` have
  distinct stems, so this stage didn't reintroduce ADR-0011's bug class.

**NOT verified, and cannot be, in this environment:**
- `timer_isr.asm` itself — never assembled (no `nasm` here), never
  executed. Careful static review only.
- Real hardware/QEMU interrupt delivery, real `iretq` behavior, real PIC
  remap/EOI sequencing, real PIT timing.
- Whether the demo's serial output actually shows interleaved `1`/`2`/`3`
  digits (the intended proof of real preemption) rather than sequential
  runs, a crash, or a hang.
- Stability across many repeated preemption cycles on real hardware.

Per this project's own stated policy: an environment gate that cannot be
executed is marked UNVERIFIED, not converted into a claimed pass. Stage F
is NOT being declared complete on the strength of the evidence above
alone — see the v0.3 implementation status document for the exact
remaining steps only a real QEMU/VirtualBox boot can close out.

## Post-implementation fixes (found via careful re-review, not real hardware evidence — that still hasn't been available)

Two real bugs were found and fixed after this ADR's initial implementation, before any actual QEMU/VirtualBox run was reported:

1. **Hardcoded, unverified CS selector.** `idt.c`'s `set_gate()` originally hardcoded `idt[vector].selector = 0x08` with a comment asserting it "reuses whatever CS Limine's GDT set up" — never actually verified. Fixed by reading the real CS at runtime instead. Then found the exact same hardcoded assumption independently in `thread_prepare_preemptive_entry()`'s synthetic frame construction (`frame->cs = 0x08`) — fixing only the IDT side would have left two different, independently-hardcoded "sources of truth" for the kernel's code segment that happened to agree only if `0x08` was correct all along. Root-fixed by introducing one shared function, `arch_read_current_cs()` (`preempt.h`), that both `idt.c` and `thread.c` call — verified via real disassembly that both compile to an actual `mov %cs` instruction, not a constant.

2. **Stack alignment before the C call in `timer_isr.asm` — kept as defensive insurance, corrected explanation.** An earlier version of this entry claimed the CPU guarantees 16-aligned RSP at interrupt entry, and that 15 register pushes (120 bytes) then left RSP at 8-mod-16, "violating" the pre-call requirement. Re-derived carefully and that reasoning had the entry alignment backwards: for a no-error-code vector, the CPU's documented behavior (round the interrupted RSP down to 16, then push RFLAGS/CS/RIP from there) actually leaves RSP at 8-mod-16 at the exact moment the ISR begins — not 16-aligned. Continuing the arithmetic from the correct starting point, 15 pushes (120 mod 16 = 8) bring RSP back to 0-mod-16 — i.e. *already* correctly aligned for the call, for this specific vector. The `and rsp, -16` before the call was kept anyway (mechanism unchanged) as unconditional defensive insurance rather than an active fix: a genuine no-op when RSP is already aligned, harmless either way since the very next instruction (`mov rsp, rax`) completely discards this rsp value regardless, and it removes any dependency on this specific push-count arithmetic staying correct if the file is ever edited later.

Both were found through skeptical re-reading and, for the second, real arithmetic re-verification — not from QEMU evidence, since none has been available. See the v0.3 implementation status doc for the current, honest verification boundary.

## Alternatives considered
- **Deferred/flag-based "lazy" preemption** (ISR just sets a flag; the
  actual switch happens later at the next cooperative yield point):
  rejected — doesn't satisfy the actual requirement of demonstrating
  real, timer-driven switching; it would just be cooperative scheduling
  with extra steps.
- **Reusing `__attribute__((interrupt))` for the timer, with the C body
  calling `context_switch()` directly:** rejected — analyzed in detail
  and found unsound: the interrupted thread's cooperative `context.rsp`
  would never be updated to reflect its actual (mid-interrupt) stack
  position, since the interrupt attribute's compiler-generated epilogue
  never runs if `context_switch()`'s `ret` jumps away first — exactly
  the "conflating the two mechanisms" hazard this design explicitly
  avoids.
- **Full trap-based unification (xv6-style):** correct long-term
  approach if v0.4+ ever needs cooperative and preemptive switching to
  interoperate on the same threads, but substantially more
  infrastructure than this stage's minimum requirement — explicitly
  deferred, not solved here.
