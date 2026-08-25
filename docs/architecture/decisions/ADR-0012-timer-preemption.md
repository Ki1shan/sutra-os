# ADR-0012: Timer-Driven Preemptive Scheduling (v0.3 Stage F)

## Status
Implemented, host-verified (129/129 tests, real execution), and **VERIFIED
IN REAL QEMU (2026-08-25): genuine timer-driven preemption confirmed by
interleaved 1/2/3 serial output with zero faults.** See "Real QEMU
evidence, second run" and "Verification status" below for the exact
evidence and its precise boundary (QEMU confirmed; VirtualBox/bare-metal
still not run).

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
  general-purpose registers + the five words the CPU pushes on interrupt
  entry in long mode: RIP, CS, RFLAGS, **RSP, SS** (160 bytes, 20×8).
  Matching exactly what `timer_isr.asm`'s push sequence plus the CPU's
  own interrupt-entry push produce on the interrupted thread's stack. The
  RSP/SS words are NOT optional even ring0→ring0: long mode always pushes
  and `iretq` always pops all five (unlike protected mode). Omitting them
  from the synthetic first-entry frame was the second Stage F fault — see
  "Real QEMU evidence, second run" below.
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

## A precise alignment bug caught before it shipped (and later superseded — see correction note)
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

> **CORRECTION (2026-08-25, after the second real QEMU run).** The
> analysis above was built on a subtly wrong model of `iretq`: it assumed
> that after `timer_isr.asm`'s 15 pops and the `iretq`, RSP would end up
> at `preempt_rsp + sizeof(frame)` — i.e. that `iretq` pops only three
> CPU words (RIP/CS/RFLAGS) and the resumed RSP is wherever the pop leaves
> the stack pointer. That is the *legacy protected-mode* model. In long
> mode `iretq` **always** pops five words — RIP, CS, RFLAGS, **RSP, SS** —
> so the resumed RSP is whatever value sits in the frame's own RSP slot,
> loaded explicitly by `iretq`, **not** a function of where the pop
> happens to land. The frame is now 160 bytes (the two extra words), and
> the 8-mod-16 property is achieved directly and unmistakably by setting
> `frame->rsp = stack_top - 8` in `thread_prepare_preemptive_entry()`.
> The `test_preempt_frame.c` check was corrected to read `frame->rsp`
> (the value `iretq` actually loads) rather than the old
> `preempt_rsp + sizeof` arithmetic. This was not a weakening of the
> test — the old formula encoded the wrong architectural model; the new
> one checks the real field, and additionally asserts that RSP lands
> inside the thread's own stack (which the old formula never checked).
> See the "Real QEMU evidence, second run" section for why this mattered:
> the missing RSP/SS words were the literal cause of a #PF→#DF cascade.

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

## Real QEMU evidence, second run (2026-08-25): Stage F CONFIRMED

The diagnostic build above was booted in real QEMU (headless,
`-serial file:… -d int`). The environment had changed since the first
run: a WSL Kali toolchain (`gcc`, `nasm`, `xorriso`, `qemu-system-x86_64`,
vendored Limine) is now available, so `make iso` and a real QEMU boot —
previously impossible in the sandbox — became real, repeatable steps.
Building with host `gcc` as the freestanding compiler
(`make CC=gcc LD=gcc iso`) is the ADR-0004 deviation, used deliberately
because no `x86_64-elf-gcc` exists here.

The `-d int` log named the fault precisely (this is exactly the
per-vector diagnosis capability rebuilt in the first run paying off).
**Two distinct, real bugs were found and root-caused from actual
register evidence — neither by guessing:**

1. **HHDM translation (page fault #1, CR2 in low physical memory).** The
   first fault was a supervisor write to an unmapped *physical* address:
   `thread_create()` used the raw `physical_page_alloc()` address directly
   as a stack, but under Limine base revision 2 only the HHDM window and
   kernel image are mapped — low physical memory is *not* identity-mapped.
   Fixed by requesting Limine's HHDM offset
   (`kernel/include/limine.h`, `kernel_main()`), handing it to the PMM
   (`pmm_set_hhdm_offset()`), and translating each stack frame through it
   (`pmm_phys_to_virt()` in `thread_create()`). Runtime-confirmed: the
   boot log prints `[hhdm] higher-half direct map offset =
   0xffff800000000000`, and `Requests count: 3`. Defaults to offset 0 on
   the host, so every unit test is byte-for-byte unaffected.

2. **Missing RSP/SS in the synthetic first-entry frame (page fault #2 →
   double fault).** With the HHDM fix in place, the first `iretq` into a
   brand-new thread still faulted — but now the `-d int` frame was
   unambiguous: `v=0e` then `v=08`, with **`SS=0x0000` (null) and
   `RSP=0xffffffffffffffe8` (garbage)**, `CR2 = RSP−8`. That is the exact
   signature of `iretq` loading RSP and SS from uninitialized memory. Root
   cause: `struct preempt_frame` and `thread_prepare_preemptive_entry()`
   synthesized only RIP/CS/RFLAGS — the *legacy protected-mode* count —
   but long-mode `iretq` unconditionally pops five words including RSP:SS
   (see the correction note above). Because the brand-new thread got a
   garbage RSP, its first `call` faulted; the `#PF` handler then couldn't
   push its own frame onto that garbage stack, cascading `#PF → #DF` (and
   silently — no `[FAULT]` line ever printed, because no handler could
   even begin). A genuinely *interrupted* thread never hit this: the CPU's
   real five-word frame physically exists on its stack. Only the
   *synthesized* first-entry frame was short. Fixed by adding `rsp`/`ss`
   to the frame, setting `frame->rsp = stack_top - 8` and
   `frame->ss = arch_read_current_ss()` (a runtime read, the SS analogue
   of the existing `arch_read_current_cs()` — never hardcoded).

**The proof the stage was asked to produce (same 8-second QEMU boot):**
- `634` timer interrupts (`v=20`) logged by QEMU independently — the
  timer really fires.
- `0` of every fault vector (no `v=0e`, `v=08`, `v=0d`), `0`
  `check_exception` markers, `0` `[FAULT]` dumps on serial — the cascade
  is genuinely eliminated, not masked or recovered.
- `547` id digits emitted, balanced across all three threads
  (`1`→184, `2`→182, `3`→181) — fair round-robin, empirically.
- `484` adjacent-differing transitions across `485` maximal same-id runs
  (a sequential, no-preemption run would be ~3 runs); longest single run
  = `2`. The stream begins `112312231231233123112312231233123122…` —
  genuine, tight, unfakeable interleaving of three otherwise-non-yielding
  threads. This is precisely the `"1213213123…"` evidence this stage
  defined as proof, versus the `"111…222…333…"` that would have meant no
  real preemption.

## Verification status

**Real, executed host-test evidence (unchanged from before the QEMU run,
still passing):**
- `test_preempt_frame.c` (11/11) — frame field correctness (now
  including the `rsp`/`ss` fields the double-fault fix added) and exact
  post-`iretq` alignment arithmetic read from the field `iretq` actually
  loads.
- `test_timer_preempt.c` (17/17) — `timer_preempt_decide_core()`'s
  round-robin correctness across a simulated multi-tick sequence,
  including the critical case of a thread's real captured state
  correctly surviving multiple preemption cycles (not just one).
- Full host regression: 129/129 across all seven suites, zero FAIL.
- Freestanding compilation of all kernel `.c` files, zero warnings.
- `objdump`-verified zero SSE/MMX instructions across every kernel
  object file, including the newly-added ones.
- Zero object-path collisions in the real link command (`make -n all`,
  parsed programmatically) — `timer_isr.asm` and `timer_preempt.c` have
  distinct stems, so this stage didn't reintroduce ADR-0011's bug class.

**NOW VERIFIED IN REAL QEMU (2026-08-25) — items that were previously
listed here as "cannot be verified in this environment," un-gated once
the WSL Kali toolchain became available:**
- `timer_isr.asm` really assembles (`nasm`) and really executes — the
  `634` timer interrupts and the interleaved output are produced *by this
  file running*, not by static review.
- Real QEMU interrupt delivery, real `iretq` behavior (this is precisely
  what the RSP/SS fix corrected), real PIC remap/EOI sequencing, real PIT
  timing — all exercised across an 8-second boot with zero faults.
- The serial output genuinely shows interleaved `1`/`2`/`3` digits
  (`484` transitions across `547` digits), not sequential runs, a crash,
  or a hang — the exact proof this stage was defined against.

**STILL NOT verified (honest remaining boundary):**
- **VirtualBox** — never booted there. QEMU and VirtualBox differ in
  PIC/APIC and timer emulation; QEMU success does not transitively prove
  VirtualBox.
- **Real bare-metal hardware** — never run on a physical machine.
- **Long-duration stability** — proven stable across ~634 interrupts /
  8 seconds, not across hours or millions of cycles.
- **Cooperative + preemptive mechanisms mixed on the same threads** —
  still explicitly out of scope (see the scope-limitation section above);
  the QEMU run exercised preemptive-only threads.

Per this project's own stated policy, each remaining item above is marked
UNVERIFIED rather than assumed to pass. Stage F's core requirement —
genuine timer-driven preemption demonstrated by interleaved output in a
real emulator — IS now met and verified; the boundary above is what
"verified in QEMU" specifically does and does not cover.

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
