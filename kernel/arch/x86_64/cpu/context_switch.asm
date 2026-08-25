; kernel/arch/x86_64/cpu/context_switch.asm
;
; void context_switch(struct cpu_context *old, struct cpu_context *new);
;
; System V AMD64 calling convention: rdi = old, rsi = new.
;
; Saves the currently-executing thread's callee-saved registers into
; *old, then restores the incoming thread's callee-saved registers from
; *new, including rsp — meaning execution continues on the INCOMING
; thread's stack from that point on. The final `ret` pops whatever
; return address is on top of that stack: for a thread that has run
; before, that's wherever it was when it last called into
; context_switch() itself (i.e. exactly where it left off); for a
; thread running for the very first time, that's the entry-point
; address kernel/proc/thread.c's thread_prepare_entry() deliberately
; placed there before this thread was ever handed to context_switch()
; — see that function's comment for why this works without
; context_switch() needing to know or care which case it is.
;
; Field offsets below match kernel/arch/x86_64/cpu/context.h's struct
; cpu_context exactly — verified via a real host compile (offsetof) at
; the time this was written: 0, 8, 16, 24, 32, 40, 48. If context.h's
; field order ever changes, this file MUST change with it; nothing
; enforces that automatically, so context.h's own comment says the same
; thing pointing back here.
;
; Only the System V AMD64 ABI's callee-saved registers are touched:
; rbx, rbp, r12, r13, r14, r15, rsp. Caller-saved registers (rax, rcx,
; rdx, rsi, rdi, r8-r11) are NOT saved/restored here — the ABI already
; guarantees whoever CALLS context_switch() has preserved anything it
; still needs across the call, exactly like any other function call.
;
; No FPU/SSE/XMM/MMX register is touched anywhere in this file. See
; ADR-0010 and context.h: none exists to save, and the whole kernel is
; built with -mno-sse -mno-sse2 -mno-mmx -mno-80387 specifically so no
; compiler-generated code, anywhere, ever needs one.
;
; NOT YET VERIFIED ON REAL HARDWARE. This exact register-save/restore
; logic was proven correct via real execution using a GNU-as (AT&T
; syntax) host-side twin — see tests/kernel/context_switch_host_verify.S
; and tests/kernel/test_context_switch_host.c — because this
; environment has no nasm to assemble THIS file with. The host twin is
; a verification aid, not this file; this file still needs a real
; QEMU/VirtualBox boot to be considered proven, same as every other
; piece of assembly in this project (entry.asm, halt.asm) always has.

bits 64

section .text

global context_switch

context_switch:
    ; --- Save the outgoing thread's context into *old (rdi) ---
    mov [rdi + 0],  rbx
    mov [rdi + 8],  rbp
    mov [rdi + 16], r12
    mov [rdi + 24], r13
    mov [rdi + 32], r14
    mov [rdi + 40], r15
    mov [rdi + 48], rsp

    ; --- Restore the incoming thread's context from *new (rsi) ---
    mov rbx, [rsi + 0]
    mov rbp, [rsi + 8]
    mov r12, [rsi + 16]
    mov r13, [rsi + 24]
    mov r14, [rsi + 32]
    mov r15, [rsi + 40]
    mov rsp, [rsi + 48]  ; MUST be last: everything after this point
                         ; executes on the incoming thread's stack.

    ret                  ; pops the incoming thread's saved return
                         ; address (or, on first run, the entry point
                         ; thread_prepare_entry() placed there) and
                         ; jumps there.
