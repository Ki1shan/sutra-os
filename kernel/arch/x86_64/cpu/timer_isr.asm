; kernel/arch/x86_64/cpu/timer_isr.asm
;
; v0.3 Stage F: the preemptive timer interrupt entry point.
;
; This is DELIBERATELY hand-written assembly, not GCC's
; __attribute__((interrupt)) (which idt.c still correctly uses for the
; 32 exception handlers and was verified, in Stage E, to generate
; correct iretq-based code for RESUMING THE SAME interrupted context).
; That verified behavior does not extend to this file's actual job:
; sometimes resuming a DIFFERENT thread's previously-saved state
; instead. GCC's interrupt attribute has no mechanism for that — its
; generated epilogue always returns to whatever it saved at its own
; entry. Only hand-written assembly can swap in a different saved
; frame before the final iretq, which is exactly what this file does.
;
; *** NOT VERIFIED ON REAL HARDWARE. Cannot be. ***
; This environment has no nasm to assemble this file, no QEMU/VirtualBox
; to boot it, and no safe way to host-test real interrupt/iretq
; semantics (unlike the cooperative context_switch mechanism, which had
; a real, executed GNU-as host twin — see
; tests/kernel/context_switch_host_verify.S). What IS verified, real,
; and executed: the exact frame layout and alignment arithmetic this
; file depends on (kernel/arch/x86_64/cpu/preempt.h,
; tests/kernel/test_preempt_frame.c — 11/11 passing, now including the
; long-mode five-word iretq frame's rsp/ss fields), and the C decision
; logic this file calls into (tests/kernel/test_timer_preempt.c). The
; assembly mechanics below are correctness-reviewed as carefully as
; static review allows, but genuinely require a real QEMU/VirtualBox
; boot before being trusted — same bar as every other piece of hand-
; written assembly in this project, just with more at stake if wrong.
;
; Push order (chronological) — MUST exactly match
; kernel/arch/x86_64/cpu/preempt.h's struct preempt_frame field order,
; which lists fields from LOW address to HIGH, i.e. in REVERSE of this
; push order (last pushed = lowest address = first field in the struct):
;   push rax, rbx, rcx, rdx, rsi, rdi, rbp, r8, r9, r10, r11, r12, r13,
;   r14, r15
; After all 15 pushes, RSP points at the r15 slot — the lowest address
; of the full frame, with the CPU-pushed interrupt frame sitting just
; above it at higher addresses. That CPU frame is FIVE words in long
; mode — RIP, CS, RFLAGS, RSP, SS (low to high) — NOT three: long mode
; pushes SS:RSP on every interrupt, even this same-privilege
; ring0->ring0 one with no privilege change (unlike 32-bit protected
; mode, which would push only three here). This whole region, from RSP
; through SS, is exactly what "resume this exact point via iretq" needs —
; and it's also exactly the shape
; thread_prepare_preemptive_entry() (thread.c) synthesizes for a
; thread's first-ever preemptive entry (all five CPU words included), so
; this same pop+iretq sequence correctly handles both a
; genuinely-interrupted thread and a brand-new one, with no
; special-casing.

bits 64

section .text

global timer_isr_entry
extern timer_preempt_decide  ; kernel/arch/x86_64/cpu/timer_preempt.c
extern sched_post_switch     ; ditto — v0.8 SMP switch completion (see below)
                              ; uint64_t timer_preempt_decide(uint64_t current_rsp);
                              ; returns the rsp to resume with — either
                              ; the same one handed in (no switch) or a
                              ; DIFFERENT thread's previously-saved
                              ; preempt_rsp (switch).

timer_isr_entry:
    push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15

    ; rdi = first SysV argument = current rsp (pointer to the full
    ; frame we just built, with the CPU's five-word interrupt frame
    ; RIP/CS/RFLAGS/RSP/SS sitting right above it). Captured BEFORE the
    ; alignment adjustment below, since it must point at the REAL frame,
    ; not a rounded-down address.
    mov rdi, rsp

    ; Defensive stack alignment before the C call. Re-derived carefully
    ; here because an earlier version of this comment had the entry
    ; alignment backwards — corrected below, mechanism unchanged.
    ;
    ; Per the architecture, for a same-privilege (ring0->ring0)
    ; interrupt with NO error code (true for the timer/IRQ0), the CPU
    ; aligns RSP DOWN to a 16-byte boundary, then pushes the interrupt
    ; frame. In LONG MODE that frame is FIVE words — SS, RSP, RFLAGS, CS,
    ; RIP (40 bytes) — because long mode pushes SS:RSP unconditionally,
    ; even with no privilege change (this is THE fact the Stage F
    ; double-fault fix turned on; see preempt.h). Working through the
    ; arithmetic: starting from that 16-aligned point and subtracting
    ; 40 bytes (5 pushed words) lands RSP — at the exact moment this
    ; ISR begins, pointing at RIP — at 8-mod-16, NOT 16-aligned. This
    ; ISR then does 15 more pushes (120 bytes); 120 mod 16 is 8, so
    ; subtracting that from 8-mod-16 lands back at 0-mod-16 — i.e.
    ; RSP is ALREADY correctly 16-aligned by the time we reach this
    ; `call`, for this specific vector (no error code, exactly 15
    ; pushes).
    ;
    ; The `and rsp, -16` below is kept anyway, unconditionally, as
    ; defensive insurance rather than because it's fixing an active
    ; violation: it's a genuine no-op when RSP is already aligned (as
    ; derived above), costs nothing, and removes any dependency on this
    ; specific push-count arithmetic staying correct if this file is
    ; ever edited later — cheaper than re-deriving and re-verifying
    ; this exact reasoning by hand every time. Safe regardless of
    ; whether it's a no-op or a real fix: the very next instruction
    ; (`mov rsp, rax`) completely discards this rsp value either way.
    and rsp, -16
    call timer_preempt_decide
    mov rsp, rax

    ; ------------------------------------------------------------------
    ; v0.8 SMP hand-off point. RSP now points at the INCOMING thread's
    ; frame, so this CPU has physically left the OUTGOING thread's kernel
    ; stack — and that is the earliest instant at which the outgoing
    ; thread may be published back to the shared ready queue. Doing it
    ; one instruction earlier (i.e. inside timer_preempt_decide, where
    ; the pre-SMP code re-queued it) means another CPU can dequeue that
    ; thread and iretq onto the very stack this CPU is still standing on
    ; — two CPUs, one kernel stack, mutual corruption. Linux splits its
    ; switch at exactly this seam for exactly this reason
    ; (finish_task_switch).
    ;
    ; Safe to make a C call here: all 15 GPRs below are dead (they are
    ; about to be overwritten by the pops from the frame), and rbp is
    ; callee-saved across the call so it survives to restore rsp. The
    ; `and rsp, -16` is a REAL alignment fix in this spot, not the
    ; defensive no-op it is above: a synthetic first-entry frame
    ; (thread_prepare_preemptive_entry) has its rsp manufactured, not
    ; derived from a hardware interrupt push, so the arithmetic reasoned
    ; through above does not apply to it.
    mov rbp, rsp
    and rsp, -16
    call sched_post_switch
    mov rsp, rbp
    ; ------------------------------------------------------------------

    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rbp
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rbx
    pop rax

    iretq  ; pops RIP, CS, RFLAGS, RSP, SS (all five — long-mode iretq
           ; ALWAYS pops RSP:SS, even ring0->ring0) from whatever rsp now
           ; points to — resuming either the originally-interrupted
           ; thread exactly where it left off, or a different thread at
           ; its own previously-saved (or synthetic first-entry) point.
