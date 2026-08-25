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
 * r15 and ends with rax, followed by the CPU-pushed rip/cs/rflags. If
 * timer_isr.asm's push order ever changes, this struct must change
 * with it — nothing enforces that automatically.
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
    /* Below this point: pushed by the CPU itself on interrupt entry
     * (ring0->ring0, no privilege change — v0.3 has no ring 3 yet, so
     * this is the only case that can occur), NOT by timer_isr.asm's own
     * push sequence. Still part of this struct because it's part of
     * the same contiguous stack region and thread_prepare_preemptive_entry()
     * must synthesize these three fields too, for a thread's first-ever
     * preemptive entry. */
    uint64_t rip;
    uint64_t cs;
    uint64_t rflags;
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

#endif /* BUDDY_PREEMPT_H */
