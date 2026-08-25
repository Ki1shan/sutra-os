; kernel/arch/x86_64/cpu/halt.asm
;
; arch_halt_forever(): the final, deterministic state of v0.1. Disables
; interrupts and loops on hlt. This is the ONLY place v0.1 is allowed to
; "do nothing forever" on purpose — the entry.asm .hang label is a
; defensive backstop for a kernel_main() that (incorrectly) returned, not
; the intended shutdown path.

bits 64

section .text

global arch_halt_forever

arch_halt_forever:
    cli
.loop:
    hlt
    jmp .loop
