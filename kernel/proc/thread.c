/*
 * kernel/proc/thread.c
 *
 * See thread.h. Zero hardware dependency by design — host-testable
 * exactly like kernel/mm/pmm.c.
 */

#include "thread.h"
#include "process.h"
#include "../mm/pmm.h"
#include "../arch/x86_64/cpu/preempt.h"
#include <stddef.h>
#include <stdint.h>

static uint64_t next_thread_id = 1; /* 0 reserved as an explicit "no thread" sentinel, mirroring PMM's frame-0/NULL reasoning (ADR-0009) — an id of 0 must never be a real thread's id, so callers can safely treat 0 as "invalid". v0.8 SMP: bumped with __atomic_fetch_add, since two CPUs can be inside sys_spawn at once and `id++` is a read-modify-write that would hand both children the same id. */

void thread_init(struct thread *t, struct process *owner,
                  void *stack_base, uint64_t stack_size)
{
    t->id = __atomic_fetch_add(&next_thread_id, 1, __ATOMIC_SEQ_CST);
    t->state = THREAD_READY;
    t->stack_base = stack_base;
    t->stack_size = stack_size;
    t->owner = owner;
    t->next = NULL;
    t->proc_next = NULL;
    t->on_cpu = 0; /* v0.8 SMP: not live on any CPU, not queued anywhere yet */
    t->on_rq = 0;
    t->ticks = 0;  /* v0.8 Phase 7: real CPU accounting starts at a measured zero */
    t->parked = 0;

    /* Phase 3: lazy FPU starts unowned and unused — the first SSE/x87
     * instruction this thread runs traps #NM and fninit-initializes the
     * state (see include/fpu.h). The area itself is deliberately NOT
     * zeroed here: fpu_used==0 is the guard that keeps fxrstor away from
     * whatever prior contents this PMM page held. */
    t->fpu_used = 0;

    /*
     * rsp starts at the top of the stack (stacks grow downward on
     * x86_64), 16-byte aligned per the System V ABI's stack-alignment
     * requirement at a call boundary. The other cpu_context fields are
     * zeroed here — Stage C's context-switch mechanism is what actually
     * defines the initial stack frame layout needed for a thread's
     * FIRST switch-in (i.e., what context_switch() needs to find on
     * that stack to "return into" the thread's entry function). Zeroing
     * them here is a safe, inert default that Stage C will build on,
     * not a claim that this thread is switch-ready yet.
     */
    uint64_t stack_top = (uint64_t)(uintptr_t)stack_base + stack_size;
    stack_top &= ~(uint64_t)0xF; /* align down to 16 bytes */

    t->context.rbx = 0;
    t->context.rbp = 0;
    t->context.r12 = 0;
    t->context.r13 = 0;
    t->context.r14 = 0;
    t->context.r15 = 0;
    t->context.rsp = stack_top;

    process_add_thread(owner, t);
}

void thread_exit(struct thread *t)
{
    if (t->state == THREAD_TERMINATED) {
        return; // already exited
    }
    t->state = THREAD_TERMINATED;
    if (t->owner) {
        /* Atomic: sibling threads of one process can exit on different CPUs. */
        __atomic_sub_fetch(&t->owner->thread_count, 1, __ATOMIC_SEQ_CST);
    }
    process_remove_thread(t->owner, t);
}

int thread_create(struct thread *t, struct process *owner)
{
    void *phys = physical_page_alloc();
    if (phys == NULL) {
        return 0; /* PMM exhausted — caller must not enqueue this thread */
    }

    /*
     * physical_page_alloc() returns a raw PHYSICAL address. Under Limine
     * base revision 2 that address is NOT mapped in the running kernel's
     * address space (only the HHDM window and the kernel image are), so
     * using it directly as a stack — which later code WRITES through:
     * thread_prepare_preemptive_entry() below, the thread body itself,
     * and the timer ISR on preemption — page-faults. Translate to the
     * frame's HHDM alias (pmm_phys_to_virt, kernel/mm/pmm.h) so the stack
     * is actually dereferenceable. On the host the HHDM offset is 0, so
     * this is the identity and the Stage B tests (test_thread_pmm.c) still
     * observe the exact raw address they assert on. This was the Stage F
     * page fault's root cause — a write to unmapped physical CR2=0x6cf68.
     */
    void *stack = pmm_phys_to_virt((uint64_t)(uintptr_t)phys);

    thread_init(t, owner, stack, PMM_PAGE_SIZE);
    return 1;
}

void thread_destroy(struct thread *t)
{
    if (t->state != THREAD_TERMINATED) {
        thread_exit(t);
    }

    if (t->stack_base != NULL) {
        /*
         * stack_base is the HHDM virtual alias set in thread_create(); the
         * PMM bookkeeps frames by PHYSICAL address, so translate back
         * before freeing (pmm_virt_to_phys, the exact inverse of the
         * pmm_phys_to_virt() done at creation). On the host the offset is
         * 0, so this is the identity and test_thread_pmm.c's +1 free-count
         * assertion holds exactly as before.
         */
        physical_page_free((void *)(uintptr_t)pmm_virt_to_phys(t->stack_base));
        t->stack_base = NULL;
        t->stack_size = 0;
    }
    /* else: already destroyed — safe no-op, mirrors PMM's own
     * ignore-invalid-input philosophy (ADR-0009), applied here at the
     * thread-ownership level rather than relying solely on
     * physical_page_free()'s own double-free protection underneath. */
}

void thread_prepare_entry(struct thread *t, void (*entry)(void))
{
    uint64_t *stack_top = (uint64_t *)(uintptr_t)t->context.rsp;

    /* Room for one 8-byte "return address." This intentionally leaves
     * rsp at 8-mod-16, NOT 16-byte aligned — that's correct here, not a
     * bug: per the System V AMD64 ABI, RSP is 16-aligned immediately
     * BEFORE a `call` instruction executes, and `call` itself pushes an
     * 8-byte return address, so RSP is 8-mod-16 at the very moment a
     * function is entered. context_switch()'s `ret` is deliberately
     * simulating that exact moment, so this must match it exactly, not
     * "round back up to 16." (Compare: thread_init()'s raw stack_top
     * IS 16-aligned — that's correct for what IT represents: the
     * address one would `call` INTO, before any call has happened yet.) */
    stack_top -= 1;
    *stack_top = (uint64_t)(uintptr_t)entry;

    t->context.rsp = (uint64_t)(uintptr_t)stack_top;
}

void thread_prepare_preemptive_entry(struct thread *t, void (*entry)(void))
{
    uint64_t stack_top = (uint64_t)(uintptr_t)t->stack_base + t->stack_size;
    stack_top &= ~(uint64_t)0xF; /* 16-byte align down, matching thread_init()'s convention */

    /*
     * Synthesize the exact stack image that timer_isr.asm's
     * `mov rsp,preempt_rsp; pop x15; iretq` sequence consumes to enter
     * this thread for the very first time. The frame sits at the top of
     * the thread's own stack; preempt_rsp must point at its LOWEST field
     * (r15), because that's where the ISR sets RSP before its 15 pops.
     * The whole frame (160 bytes / 20 words now — see preempt.h) lands
     * within the thread's stack page: for a 4 KiB PMM-backed stack it
     * occupies the top 160 bytes, comfortably inside the page.
     */
    struct preempt_frame *frame =
        (struct preempt_frame *)(uintptr_t)(stack_top - sizeof(struct preempt_frame));

    frame->r15 = 0;
    frame->r14 = 0;
    frame->r13 = 0;
    frame->r12 = 0;
    frame->r11 = 0;
    frame->r10 = 0;
    frame->r9  = 0;
    frame->r8  = 0;
    frame->rbp = 0;
    frame->rdi = 0;
    frame->rsi = 0;
    frame->rdx = 0;
    frame->rcx = 0;
    frame->rbx = 0;
    frame->rax = 0;
    frame->rip = (uint64_t)(uintptr_t)entry;
    frame->cs  = arch_read_current_cs(); /* real runtime value — see preempt.h's comment for why this must never be hardcoded, and why it's the SAME function idt.c uses for its gate selectors */
    frame->rflags = 0x202; /* bit 1 (always set, reserved) + bit 9 (IF, interrupts enabled) */

    /*
     * *** The Stage F double-fault fix. ***
     * In x86-64 LONG MODE, iretq ALWAYS pops RSP and SS as well — even for
     * this same-privilege ring0->ring0 return with no privilege change
     * (unlike legacy protected mode, where they're popped only on a
     * privilege-level change). So a synthetic first-entry frame MUST set
     * both, or iretq loads a garbage stack pointer and null stack segment
     * from uninitialized memory — the brand-new thread's first push/call
     * then faults, cascading #PF -> #DF (post-mortem fault frame:
     * SS=0x0000, RSP=0xffffffffffffffe8). See preempt.h's struct comment.
     *
     * frame->rsp: the stack pointer entry() runs with. 8-mod-16, per the
     * System V ABI's function-entry convention — as if a `call` had just
     * pushed an 8-byte return address onto a 16-aligned stack (the same
     * requirement thread_prepare_entry() satisfies for the cooperative
     * path). iretq fully consumes this synthetic frame before entry()'s
     * first instruction runs, so entry() safely reuses that space as
     * ordinary stack going downward.
     *
     * frame->ss: the CPU's real current stack segment, read at runtime —
     * never hardcoded, exactly like frame->cs (arch_read_current_ss(),
     * preempt.h).
     */
    frame->rsp = stack_top - 8;
    frame->ss  = arch_read_current_ss();

    t->preempt_rsp = (uint64_t)(uintptr_t)frame;
}

void thread_prepare_user_entry(struct thread *t)
{
    /*
     * Phase 3 (SSE enablement): seed the initial USER RSP 8 bytes below
     * the user stack top, exactly like the kernel-thread path above.
     * These freestanding user programs are compiled by GCC as ORDINARY
     * functions: their _start prologues account for a return address
     * that was never pushed, expecting RSP = 8 (mod 16) at entry. With
     * the old RSP = user_stack_top (0 mod 16), every derived stack
     * offset was misaligned by 8 — invisible while userspace was
     * -mno-sse, but a guaranteed #GP the moment -msse2 code executed
     * `movdqa`/`movaps` against a stack buffer (observed live:
     * init.elf's term_print, vectorized 16-byte copy, #GP(0) at
     * 0x40816b). Emulating the call that never happened restores the
     * ABI invariant the compiler was compiled to assume. The 8-byte
     * slot above RSP holds no data — user pushes land strictly below
     * RSP — and nothing reads [rsp] at entry (no argc/argv convention
     * exists in these freestanding programs).
     *
     * NOTE the two stacks: the synthetic preempt_frame itself lives on
     * the thread's KERNEL stack (stack_top below = t->stack_base +
     * t->stack_size — context_switch pops it in ring 0); only
     * frame->rsp points into the USER stack (t->user_stack).
     */
    uint64_t stack_top = (uint64_t)(uintptr_t)t->stack_base + t->stack_size;
    stack_top &= ~(uint64_t)0xF;

    struct preempt_frame *frame =
        (struct preempt_frame *)(uintptr_t)(stack_top - sizeof(struct preempt_frame));

    frame->r15 = 0;
    frame->r14 = 0;
    frame->r13 = 0;
    frame->r12 = 0;
    frame->r11 = 0;
    frame->r10 = 0;
    frame->r9  = 0;
    frame->r8  = 0;
    frame->rbp = 0;
    frame->rdi = 0;
    frame->rsi = 0;
    frame->rdx = 0;
    frame->rcx = 0;
    frame->rbx = 0;
    frame->rax = 0;

    frame->rip = t->user_entry;
    frame->cs  = 0x20 | 3; /* GDT_SEL_UCODE | 3 */
    frame->rflags = 0x202; /* IF=1 */
    /* USER stack, 8 bytes down: see the ABI comment above. t->user_stack is
     * page-aligned (0x00007FFFFFFFF000), so -8 yields the required 8-mod-16
     * "as-if-called" RSP for GCC-compiled _start. */
    frame->rsp = t->user_stack - 8;
    frame->ss  = 0x18 | 3; /* GDT_SEL_UDATA | 3 */

    t->preempt_rsp = (uint64_t)(uintptr_t)frame;
}
