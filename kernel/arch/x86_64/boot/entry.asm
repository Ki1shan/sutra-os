; kernel/arch/x86_64/boot/entry.asm
;
; Entry point Limine transfers control to. Per the Limine boot protocol,
; at this point:
;   - CPU is in 64-bit long mode.
;   - Paging is already enabled by the bootloader (base revision 2 tag
;     requested in kernel_main.c requests unconditional identity+HHDM
;     mapping of the first 4GiB regardless of memory type — see
;     ADR-0006 — which is what lets vga_console.c touch 0xB8000
;     directly without a separate HHDM request).
;   - Interrupts are disabled.
;   - RSP points to a valid, bootloader-provided stack (Limine guarantees
;     at least 64KiB). v0.1 uses this stack directly; it does not set up
;     its own, since there is nothing yet (no threads) that would need to.
;   - All other register state is otherwise unspecified per protocol.
;
; This stub's only job: make the CPU state explicit and safe, then hand
; off to C. It does not implement a 32-bit -> 64-bit transition (Limine
; already did that) and does not set up page tables (Limine already did
; that) — that is the entire point of choosing Limine (ADR-0002).

bits 64

section .text

global _start
extern kernel_main

_start:
    ; Explicit, not assumed: interrupts must be off before we do anything.
    ; The protocol says they already are, but this makes the invariant
    ; visible in the entry code rather than relying on an unwritten
    ; guarantee.
    cli

    ; Clear the direction flag. Not guaranteed clear by the protocol, and
    ; some future compiler-generated string operations could misbehave
    ; if it isn't.
    cld

    ; Hand off to the freestanding C kernel. kernel_main() is documented
    ; (kernel.h) never to return.
    call kernel_main

    ; kernel_main() must not return, but if something goes wrong (e.g. a
    ; bug during bring-up), do not fall through into undefined memory.
    ; Halt deterministically instead — this is a defensive backstop, not
    ; the primary halt path (that's arch_halt_forever, called from
    ; kernel_main itself).
.hang:
    cli
    hlt
    jmp .hang
