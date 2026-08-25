# ADR-0010: No SSE/FPU Codegen in Kernel Code (Compiler-Enforced)

## Status
Accepted. Root cause of the v0.2 PMM hang, proven not guessed. The
diagnostic infrastructure used to prove it (a temporary IDT and
per-instruction serial tracing) has since been removed as part of the
v0.2 finalization pass — see ADR-0011. This ADR retains the investigation
narrative because it explains *why* the fix works, not because the
infrastructure itself still exists.

## Context
`pmm_init()`'s initial bitmap-fill loop (`kernel/mm/pmm.c`, the two
128 KiB `frame_bitmap`/`usable_bitmap` arrays) is a plain, regular,
branch-free byte-fill over static memory — exactly the shape GCC's
auto-vectorizer targets at `-O2`. Reproduced the actual generated code:

```
pcmpeqd %xmm1,%xmm1      ; build an all-1s 128-bit register
pxor    %xmm0,%xmm0      ; build an all-0s 128-bit register
movaps  %xmm1,0x0(%rax)  ; store 16 bytes at a time
movaps  %xmm0,0x0(%rax)
```

x86-64 treats SSE2 as baseline for the ISA, so the compiler defaults to
targeting it — but *using* an SSE instruction still requires the CPU to
be in a state that permits it: `CR4.OSFXSR` must be set, `CR0.EM` must be
clear. Neither Limine nor this kernel's entry stub (`entry.asm`) has ever
touched CR0/CR4 for this — there is no reason to have, since nothing in
the kernel was ever intentionally written to use SSE. The very first time
compiler-generated code silently used it anyway (this loop, at `-O2`),
the CPU correctly raised an exception on the unexpected instruction — and
because no IDT existed at all at the time, that became an unhandled
fault: no crash message, no reboot visible under QEMU's `-no-reboot`,
just silence.

Proof required a purpose-built, temporary diagnostic IDT
(`kernel/arch/x86_64/cpu/idt.{c,h,asm}`, since removed) reporting
vector/error-code/faulting-RIP/CR2 over serial, plus `PMM_DEBUG_TRACE`-
gated tracing in `pmm.c` (also since removed) to bisect exactly where
execution died. Both were explicitly scoped as forensic-only from the
start and removed once this ADR's fix was confirmed working against real
hardware — see ADR-0011 for the finalization pass. Only the fix below
(the compiler flags) is permanent kernel surface; the IDT was never part
of the v0.2 specification and was correctly scoped as temporary.

Everything else in the kernel was checked and found NOT to trigger this:
`vga_console.c`'s framebuffer clear loop is shaped almost identically
(a regular fill loop over a large buffer) but writes through a
`volatile uint32_t *` pointer — `volatile` forces each store to happen
individually, in program order, which blocks the compiler from batching
them into a wide SSE store. `pmm.c`'s bitmap arrays are plain (correctly
so — there's no reason to make an internal bitmap `volatile`), which is
exactly why they, and only they, were vectorizable.

## Decision
Compile all kernel code with `-mno-sse -mno-sse2 -mno-mmx -mno-80387`,
applied kernel-wide via the shared `CFLAGS` in the `Makefile` — not
file-by-file, and not as a one-off fix scoped to `pmm.c`. This tells GCC
never to use the FPU/MMX/SSE register file or instruction set for
anything, including its own auto-vectorization decisions, for any
current or future kernel source file.

**Not chosen: actually enabling SSE** (setting `CR4.OSFXSR`/clearing
`CR0.EM` in `entry.asm`, so the CPU state matches what the compiler
already assumes). That would also fix this specific crash, and is the
textbook approach many kernels eventually take — but it was explicitly
ruled out for this milestone: enabling SSE correctly for real use also
implies eventually needing FXSAVE/FXRSTOR-based FPU context save/restore
once there's more than one execution context to switch between (v0.3's
scheduler), which is a real subsystem, not a one-line fix, and squarely
out of v0.2's scope. Disabling SSE codegen entirely is the smaller,
fully-contained fix: it makes the *lack* of FPU/SSE state management
correct-by-construction (the compiler simply never emits instructions
that would need it), rather than partially enabling a capability with no
context-switching support behind it yet.

## Consequences
- Any future kernel C file inherits this protection automatically via
  the shared `CFLAGS` — no file-by-file discipline required, no risk of
  a future contributor writing an innocuous-looking loop that silently
  reintroduces this exact bug.
- If a future milestone (plausibly v0.7's Buddy Runtime, or any kernel
  code that legitimately needs floating point) needs SSE/FPU, that work
  must explicitly: (a) remove these flags for the relevant compilation
  units, (b) properly enable CR0/CR4 SSE state, and (c) implement real
  FXSAVE/FXRSTOR-based context save/restore as part of whatever process/
  thread-switching mechanism exists by then (v0.3+). This ADR's
  decision does not need to be revisited to do that — it's already
  scoped as "until a real FPU context-switch mechanism exists."
- No behavior change for anything that was already working — verified
  the whole kernel compiles clean under the new flags, and `objdump`
  confirms zero SSE/MMX instructions anywhere in the resulting object
  files.
- Host-side testing (`make test`) is unaffected — these flags are
  kernel-`CFLAGS`-only; the host `gcc` invocation for
  `tests/kernel/test_pmm.c` never carried them and doesn't need to,
  since that binary runs as a normal, already-FPU-enabled Linux process.

## Alternatives considered
- **Enable SSE properly at boot (CR0/CR4):** rejected for this
  milestone — see "Not chosen" above. Revisit when a real consumer of
  floating point exists alongside real context-switching.
- **Disable auto-vectorization only (`-fno-tree-vectorize`), leave SSE
  otherwise available:** rejected — narrower than necessary. It would
  stop the vectorizer specifically but leaves the door open for any
  *other* GCC codegen path that might reach for an XMM register (e.g.,
  certain struct-copy or built-in-function lowering strategies), for no
  benefit over the broader, simpler `-mno-sse*` flags, which foreclose
  the entire register class outright.
