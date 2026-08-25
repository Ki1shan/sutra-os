/*
 * kernel/arch/x86_64/cpu/preempt.h
 *
 * v0.3 Stage F: the PREEMPTIVE switch mechanism's full-register frame
 * layout — genuinely separate from context.h's cpu_context, which is
 * the cooperative mechanism's minimal callee-saved-only representation.
 * See thread.h's preempt_rsp field comment for why these two are never
 * unified.
 *
 * Field order matches kernel/arch/x86_64/cpu/timer_isr.asm's push
 * sequence EXACTLY — that file pushes rax, rbx, rcx, rdx, rsi, rdi,
 * rbp, r8, r9, r10, r11, r12, r13, r14, r15 in that chronological
 * order, meaning r15 (pushed last) ends up at the LOWEST address —
 * this struct lists fields from low address to high, so it starts with
 * r15 and ends with rax, followed by the five CPU-pushed words
 * rip/cs/rflags/rsp/ss (in long mode the CPU pushes SS:RSP too, even
 * ring0->ring0 — see the struct's inline comment). If timer_isr.asm's
 * push order ever changes, this struct must change with it — nothing
 * enforces that automatically.
 */

#ifndef BUDDY_PREEMPT_H
#define BUDDY_PREEMPT_H

#include <stdint.h>

struct preempt_frame {
    uint64_t r15;
    uint64_t r14;
    uint64_t r13;
    uint64_t r12;
    uint64_t r11;
    uint64_t r10;
    uint64_t r9;
    uint64_t r8;
    uint64_t rbp;
    uint64_t rdi;
    uint64_t rsi;
    uint64_t rdx;
    uint64_t rcx;
    uint64_t rbx;
    uint64_t rax;
    /*
     * Below this point: the interrupt frame the CPU itself pushes on
     * interrupt entry (and pops on iretq), NOT by timer_isr.asm's own
     * push sequence.
     *
     * *** CRITICAL x86-64 LONG-MODE FACT ***
     * In long mode the CPU ALWAYS pushes all FIVE of these words — and
     * iretq ALWAYS pops all five — EVEN for a same-privilege ring0->ring0
     * interrupt with no privilege-level change. This is the key
     * difference from legacy 32-bit protected mode, where SS:RSP are
     * pushed/popped only when the privilege level actually changes. v0.3
     * has no ring 3 yet, so every interrupt here is ring0->ring0 — but
     * that does NOT reduce the frame to three words the way it would in
     * protected mode. It is still five.
     *
     * Consequence for thread_prepare_preemptive_entry() (thread.c): a
     * thread's first-ever preemptive entry is reached via iretq, so its
     * synthetic frame MUST supply ALL FIVE of these fields — rip, cs,
     * rflags, AND rsp, ss. An earlier revision synthesized only the first
     * three; iretq then loaded rsp and ss from uninitialized stack
     * memory, handing the brand-new thread a garbage stack pointer and
     * null stack segment. Its first push/call faulted, and because that
     * fault's own handler couldn't push its exception frame onto the
     * garbage stack either, it cascaded #PF -> #DF (the Stage F
     * double-fault post-mortem: fault frame showed SS=0x0000,
     * RSP=0xffffffffffffffe8 — precisely the two fields that were left
     * unset). A genuinely-interrupted thread never hit this because the
     * CPU's real five-word frame physically exists on its stack; only the
     * synthesized first-entry frame was short.
     *
     * Field order below is low-address -> high-address, matching how the
     * CPU lays the frame out (rip lowest, ss highest). */
    uint64_t rip;
    uint64_t cs;
    uint64_t rflags;
    uint64_t rsp;
    uint64_t ss;
};

/*
 * Reads the CPU's ACTUAL current code segment selector at runtime.
 *
 * This exists because of a real, confirmed bug: kernel/arch/x86_64/cpu/idt.c's
 * IDT gate setup originally hardcoded 0x08 as "the kernel code segment,"
 * asserted as fact but never actually verified. That was fixed by
 * reading CS at runtime instead — but kernel/proc/thread.c's
 * thread_prepare_preemptive_entry() had the SAME hardcoded 0x08
 * assumption, independently, for the synthetic frame's CS field used
 * when iretq-ing into a thread for the first time. Fixing one without
 * the other would have left two DIFFERENT sources of truth for "the
 * kernel's code segment" that happen to agree only if 0x08 was right
 * all along — exactly the inconsistency this function exists to close.
 *
 * Both idt.c and thread.c call THIS SAME function rather than each
 * independently executing `mov %cs` — even though CS is invariant
 * throughout v0.3's execution (no ring transitions, no segment
 * reloads, so two independent reads would in practice always agree),
 * routing both through one implementation means there is exactly one
 * place this logic exists, not two that must be kept manually in sync.
 */
static inline uint16_t arch_read_current_cs(void)
{
    uint16_t cs;
    __asm__ volatile ("mov %%cs, %0" : "=r"(cs));
    return cs;
}

/*
 * Reads the CPU's ACTUAL current stack segment selector at runtime.
 *
 * The exact SS analogue of arch_read_current_cs() above, and it exists
 * for the exact same reason: thread_prepare_preemptive_entry()'s
 * synthetic frame needs a real SS value for the first-entry iretq to
 * pop (long mode pops SS unconditionally — see struct preempt_frame's
 * comment). Reading it at runtime, rather than hardcoding a "kernel data
 * segment" constant, keeps this correct wherever the code runs and
 * keeps a single source of truth for the current SS — the same
 * discipline applied to CS. Under v0.3 (no ring transitions, no segment
 * reloads) SS is invariant, so a runtime read is both cheap and stable.
 */
static inline uint16_t arch_read_current_ss(void)
{
    uint16_t ss;
    __asm__ volatile ("mov %%ss, %0" : "=r"(ss));
    return ss;
}

#endif /* BUDDY_PREEMPT_H */
