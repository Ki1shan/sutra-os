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

static uint64_t next_thread_id = 1; /* 0 reserved as an explicit "no thread" sentinel, mirroring PMM's frame-0/NULL reasoning (ADR-0009) — an id of 0 must never be a real thread's id, so callers can safely treat 0 as "invalid" */

void thread_init(struct thread *t, struct process *owner,
                  void *stack_base, uint64_t stack_size)
{
    t->id = next_thread_id++;
    t->state = THREAD_READY;
    t->stack_base = stack_base;
    t->stack_size = stack_size;
    t->owner = owner;
    t->next = NULL;
    t->proc_next = NULL;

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
    t->state = THREAD_TERMINATED;
    process_remove_thread(t->owner, t);
}

int thread_create(struct thread *t, struct process *owner)
{
    void *stack = physical_page_alloc();
    if (stack == NULL) {
        return 0; /* PMM exhausted — caller must not enqueue this thread */
    }

    thread_init(t, owner, stack, PMM_PAGE_SIZE);
    return 1;
}

void thread_destroy(struct thread *t)
{
    if (t->state != THREAD_TERMINATED) {
        thread_exit(t);
    }

    if (t->stack_base != NULL) {
        physical_page_free(t->stack_base);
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
    uint64_t raw_top = (uint64_t)(uintptr_t)t->stack_base + t->stack_size;
    raw_top &= ~(uint64_t)0xF; /* 16-byte align, matching thread_init()'s convention */

    /*
     * sizeof(struct preempt_frame) is 144 bytes — a multiple of 16
     * (verified via a real offsetof/sizeof compile, not assumed).
     * Popping a 16-aligned-sized frame from a 16-aligned boundary would
     * leave the resumed thread's RSP 16-aligned, which is WRONG: per
     * the ABI, RSP must be 8-mod-16 at a function's entry (matching
     * what a real `call` leaves behind — see thread_prepare_entry()'s
     * comment for the cooperative-path version of this exact same
     * requirement). Subtracting 8 here, before placing the frame,
     * makes the frame's high boundary 8-mod-16, so that after
     * timer_isr.asm's pop sequence fully unwinds this frame, the
     * resulting RSP a freshly-entered `entry()` sees is correct.
     */
    uint64_t frame_top = raw_top - 8;

    struct preempt_frame *frame =
        (struct preempt_frame *)(uintptr_t)(frame_top - sizeof(struct preempt_frame));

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

    t->preempt_rsp = (uint64_t)(uintptr_t)frame;
}
