# Case study: the Stage F first-entry `#PF → #DF` cascade

**Version/stage:** v0.3 Stage F (timer-driven preemptive scheduling).
**Checkpoint:** git tag `v0.3-stage-f-complete` (annotated, on `master`).
**Prior checkpoint:** git tag `v0.3-baseline`.
**Primary authority:** `docs/architecture/decisions/ADR-0012-timer-preemption.md`;
frame layout and inline post-mortem in
`kernel/arch/x86_64/cpu/preempt.h`.
**Why this is a standalone case:** it is the project's clearest example of
diagnosing a kernel fault *from real emulator register evidence* rather than by
guessing, and of two genuinely independent root causes hiding behind a single
observed symptom. Both are exactly the kind of subtle, architecture-specific
long-mode behavior a future engineer (or model) is likely to get wrong again.

---

## 1. Symptom
Stage F introduced a hardware-timer interrupt that force-switches between three
threads which never voluntarily yield. The moment the preemption demo started,
the very first switch *into* a newly created thread crashed the kernel.

In the first diagnostic-poor build the only serial output was a single line —
`[idt] unhandled CPU exception (with error code) — halting` — with no vector, no
RIP, no register state. The crash was silent enough that on the double-fault path
*no `[FAULT]` line printed at all*, because no handler could even begin to run.

The expected proof of the stage was interleaved thread IDs on serial
(`1213213123…`). Instead the kernel died before producing any.

## 2. What failed
The switch *into a brand-new thread for the first time* failed. A thread that had
already run and was genuinely interrupted by the timer never hit either bug — the
distinction turned out to be the whole key (see Root cause).

Two independent defects were on that first-entry path, and the second was masked
by the first until the first was fixed:

1. The new thread's **stack was a raw physical address** used directly as a
   stack pointer.
2. The new thread's **synthetic interrupt-return frame was missing its RSP and SS
   words**, so `iretq` loaded those two registers from uninitialized memory.

## 3. Relevant error / log evidence
Two changes to the environment made the diagnosis possible, and neither was a code
fix in itself: (a) a WSL Kali toolchain (`gcc`/`nasm`/`xorriso`/`qemu-system-x86_64`
+ vendored Limine) made `make CC=gcc LD=gcc iso` and a real headless QEMU boot with
`-serial file:… -d int` repeatable; (b) the exception path was rebuilt into 32
individually-named, macro-generated per-vector handlers, each reporting vector name,
error code, RIP, CS, RFLAGS, the interrupted RSP, and — for a page fault — CR2. That
per-vector diagnosis is what turned "something crashed" into two precise register
signatures.

**Fault #1 — the page fault before the HHDM fix:** a supervisor **write** to an
unmapped **physical** address, with `CR2` pointing into *low physical memory*
(the raw page just allocated for the stack).

**Fault #2 — after the HHDM fix, the first `iretq` into a new thread:** the
`-d int` trace showed the vectors in sequence

```
v=0e   (#PF, page fault)
v=08   (#DF, double fault)
```

with the interrupt frame carrying the unmistakable signature

```
SS  = 0x0000                 (null stack segment)
RSP = 0xffffffffffffffe8     (garbage — a tiny negative offset from 0)
CR2 = RSP − 8                (the faulting push target = garbage RSP minus 8)
```

`RSP = ...ffe8` is `-24` as a signed 64-bit value; `CR2 = RSP-8` is precisely the
address a `push`/`call` would touch relative to that garbage RSP. These are the two
exact fields the synthetic frame failed to set.

## 4. Root cause

### Fault #1 — a physical address used where a virtual address was required
`thread_create()` used the address returned by `physical_page_alloc()` directly as
the thread's stack. Under **Limine base revision 2 only the HHDM window and the
kernel image are mapped** — low physical memory is *not* identity-mapped. So the
first supervisor write to that "stack" faulted on an unmapped physical address.
(This is the same physical-vs-virtual split `fat.c` and the later NIC DMA path also
have to observe: hardware/allocator addresses are physical; the CPU must touch them
through the HHDM alias.)

### Fault #2 — a long-mode `iretq` truth the synthetic frame violated
`iretq` in **long mode unconditionally pops five words** — RIP, CS, RFLAGS, **RSP,
SS** — *even for a same-privilege ring0→ring0 return with no privilege change.*
This is the crucial break from **legacy 32-bit protected mode**, where SS:RSP are
pushed/popped only on an actual privilege-level change. v0.3 has no ring 3 yet, so
every interrupt is ring0→ring0 — but that does **not** shrink the frame to three
words the way it would in protected mode.

`struct preempt_frame` and `thread_prepare_preemptive_entry()` had been built on the
protected-mode mental model: they synthesized only RIP/CS/RFLAGS. When the scheduler
did its first `iretq` into a new thread, the CPU therefore popped RSP and SS from the
two words *above* RFLAGS — uninitialized stack memory — giving the brand-new thread
a **null SS and a garbage RSP**. Its first `push`/`call` faulted (`#PF`); the page-
fault handler then tried to push its own exception frame onto that same garbage stack,
which faulted again, escalating to `#DF`. Because even the fault handler couldn't get
a valid stack, nothing printed.

**Why a genuinely-interrupted thread never hit this:** when the timer interrupts a
thread that is actually running, the CPU's real five-word frame *physically exists*
on that thread's stack, placed there by the interrupt entry. Only the *synthesized*
first-entry frame — the one the kernel writes by hand at thread-creation time so a
thread is preemptively switchable before it has ever run — was short. That is why the
bug appeared exclusively on first entry.

### The alignment corollary (same wrong model, caught in the fix)
An earlier analysis had "verified" an alignment property using the formula
`resumed_RSP = preempt_rsp + sizeof(frame)` — i.e. assuming `iretq` pops only three
words and the resumed RSP is wherever the pops land. That is again the protected-mode
model. In long mode the resumed RSP is simply *the value in the frame's own RSP slot*,
loaded explicitly by `iretq` — not a function of where the stack pointer happens to
end up. The ABI requires RSP ≡ 8 (mod 16) at a function's entry (what a real `call`
leaves behind), and that is now achieved **directly** by setting `frame->rsp =
stack_top - 8`.

## 5. Investigation performed
1. Rebuilt the exception path into per-vector handlers (real `objdump` confirmed,
   e.g., `exception_handler_14` passes `0xe` as its own vector — not a guess) so the
   next boot could name the fault. Removed a second, drifted
   `exception_vector_has_error_code()` that had disconnected from those handlers —
   the same "two sources of truth" hazard seen with the CS selector.
2. Booted in real QEMU with `-d int`; read `CR2` in low physical memory → identified
   Fault #1 as a physical/virtual mapping error, not a logic error.
3. Applied the HHDM fix, rebooted. The crash *moved*: now `v=0e` then `v=08` with
   `SS=0x0000`, `RSP=0xffffffffffffffe8`, `CR2=RSP-8`. Recognized that exact pair of
   corrupted registers as "the two fields `iretq` pops that the frame never set."
4. Cross-checked against the Intel long-mode `iretq` semantics (always pops five
   words) to confirm the synthetic frame, not the assembly `timer_isr.asm` push
   sequence, was short.

## 6. Fix implemented

**Fault #1 (HHDM translation):**
- Request Limine's HHDM offset in `kernel_main()` (`kernel/include/limine.h`),
  pass it to the PMM via `pmm_set_hhdm_offset()`, and translate each stack frame
  through `pmm_phys_to_virt()` in `thread_create()`.
- Runtime-confirmed by the boot log: `[hhdm] higher-half direct map offset =
  0xffff800000000000` and `Requests count: 3`.
- On the host the HHDM offset defaults to 0, so every unit test is byte-for-byte
  unaffected.

**Fault #2 (missing RSP/SS):**
- Add `rsp` and `ss` to `struct preempt_frame` (now **160 bytes**, 20 × 8), placed
  as the two highest words of the CPU-pushed group, matching the exact layout the
  hardware lays down.
- In `thread_prepare_preemptive_entry()` set `frame->rsp = stack_top - 8` (achieving
  the 8-mod-16 entry alignment directly and unmistakably) and
  `frame->ss = arch_read_current_ss()` — a **runtime read** of the live SS, the exact
  analogue of the existing `arch_read_current_cs()`, never a hardcoded "kernel data
  segment" constant. (The same rework replaced a hardcoded `frame->cs = 0x08` with
  `arch_read_current_cs()`, closing a matching second source of truth for CS that had
  been hidden in the synthetic frame.)
- Corrected `test_preempt_frame.c` to assert against the value `iretq` actually loads
  (`frame->rsp`), and to additionally check RSP lands inside the thread's own stack.
  This is a *strengthening*, not a weakening: the old formula encoded the wrong
  architectural model.

## 7. Validation performed
Real QEMU, same 8-second headless boot of `build/buddy-os.iso`, `-d int`:
- **634** timer interrupts (`v=20`) logged independently by QEMU — the timer really
  fires.
- **0** of every fault vector — no `v=0e`, no `v=08`, no `v=0d`; **0**
  `check_exception` markers; **0** `[FAULT]` serial dumps. The cascade is
  *eliminated*, not masked or recovered.
- **547** thread-id digits, balanced across the three threads (1→184, 2→182,
  3→181): empirically fair round-robin.
- **484** adjacent-differing transitions across **485** maximal same-id runs (a
  sequential, non-preempting run would be ~3 runs; longest single run = 2). Sample:
  `112312231231233123112312231233123122312313122312311231231231232311…`
- Host regression at the checkpoint: **129/129** across all suites, 0 FAIL, 0
  warnings — including `test_preempt_frame` (11/11, with the new `rsp`/`ss` fields
  and the corrected alignment check) and `test_timer_preempt` (17/17).

Verified boundary (unchanged project policy): QEMU/TCG only. VirtualBox, bare metal,
and multi-hour stability remain UNVERIFIED — QEMU success is not transitive.

## 8. Lessons / invariants for a future engineer
1. **Long-mode `iretq` always pops five words (RIP, CS, RFLAGS, RSP, SS), even
   ring0→ring0.** Any hand-synthesized interrupt-return frame MUST set all five. The
   protected-mode "three words unless privilege changes" model is wrong on x86-64 and
   will produce a null SS + garbage RSP the instant the frame is used.
2. **A hand-built frame is only correct if it byte-matches what the hardware lays
   down.** Do not reason about resumed RSP as "where the pops land" — `iretq` loads
   RSP from the frame's own slot. Set it explicitly (`stack_top - 8` for ABI
   alignment).
3. **Allocator/hardware addresses are physical; the CPU touches them through the
   HHDM alias.** Under Limine base rev 2, low physical memory is not identity-mapped.
   Translate through `pmm_phys_to_virt()` before dereferencing. (This recurs for FAT
   buffers and NIC DMA.)
4. **A "first-entry-only" crash points at synthesized state, not the steady-state
   path.** When a bug appears only on the first use of a thread/handler and never
   after, suspect the hand-built bootstrap frame, because the hardware-built one
   differs from it.
5. **Diagnose from real register evidence before changing code.** Per-vector fault
   reporting (vector, error code, RIP, CS, RFLAGS, RSP, CR2) turned a silent halt into
   two precise root causes. Forensic capability that has ongoing value is worth
   keeping, not scaffolding to delete.
6. **One source of truth for CPU selectors.** CS and SS were each nearly hardcoded in
   two independent places; route both through a single runtime read
   (`arch_read_current_cs` / `arch_read_current_ss`) so they cannot silently drift.
