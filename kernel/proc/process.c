/*
 * kernel/proc/process.c
 *
 * See process.h. Zero hardware dependency by design.
 */

#include "process.h"
#include "thread.h"
#include <stddef.h>

static uint64_t next_process_id = 1; /* 0 reserved as an explicit "no process" sentinel — same reasoning as thread.c's next_thread_id */

void process_init(struct process *p, const char *name)
{
    /* v0.8 SMP: `id++` is a load-modify-store. Two CPUs inside sys_spawn at the
     * same time would both read N and both publish N+1, handing two live
     * processes the SAME pid — which is also the index into syscall.c's
     * g_processes[]/g_pid_exited[] tables, so one child's exit would be reported
     * as the other's and one process would never be reaped. Same fix, same
     * reason, as thread.c's next_thread_id. */
    p->id = __atomic_fetch_add(&next_process_id, 1, __ATOMIC_SEQ_CST);

    /*
     * v0.8 Phase 7: COPY the name, do not alias it. sys_spawn's path buffer is on
     * its own kernel stack, so `p->name = name` left every spawned process holding
     * a pointer into a stack frame that was gone by the time the syscall returned.
     * No reader existed, so it never corrupted anything — but SYS_PROC_STAT is a
     * reader, and the fix belongs here, not in the reader. Bounded, always
     * NUL-terminated, truncates rather than failing (report-only field).
     * Hand-rolled loop: process.c is freestanding kernel code AND host-test code,
     * so it depends on no string.h.
     */
    unsigned i = 0;
    if (name) {
        for (; i + 1u < PROC_NAME_MAX && name[i] != '\0'; i++) {
            p->name[i] = name[i];
        }
    }
    for (; i < PROC_NAME_MAX; i++) {
        p->name[i] = '\0'; /* zero the tail too: this struct is copied out to userspace */
    }

    p->threads = NULL;
    p->thread_count = 0;
    p->caps = 0; /* v0.8: least privilege by default — the spawner (kernel_main for INIT, or sys_spawn via policy) grants authority explicitly; nothing is inferred. */
    p->parent = NULL;
    p->cancel_requested = 0u;
    p->cancel_code = 143;
    p->demand_lo = 0; /* no demand-paged BSS window until elf_load records one */
    p->demand_hi = 0;
}

void process_add_thread(struct process *p, struct thread *t)
{
    /* Insert at head — O(1), and v0.3 has no ordering requirement on a
     * process's thread list (it's ownership bookkeeping, not the
     * scheduler's ready queue, which DOES have FIFO ordering — see
     * scheduler.c). Uses proc_next, NOT next — see thread.h's comment
     * on why those must be separate fields. */
    t->proc_next = p->threads;
    p->threads = t;
    __atomic_add_fetch(&p->thread_count, 1, __ATOMIC_SEQ_CST);
}

void process_remove_thread(struct process *p, struct thread *t)
{
    (void)p;
    (void)t;
    // V0.6: We intentionally do NOT remove the thread from the linked list.
    // It remains in the list as a zombie so sys_wait can reap its resources later.
    // thread_count is decremented by thread_exit, not here.
}

/*
 * v0.8 SMP: wait until no CPU is executing on any of this process's kernel stacks.
 *
 * process_teardown() frees each owned thread's kernel stack. On one CPU that was
 * safe by construction — a thread that had exited could not still be running. On N
 * CPUs it is not: a thread's last act in SYS_EXIT is `sti; hlt` on its OWN kernel
 * stack, so the reaping parent (a different CPU) can reach teardown while that
 * stack is still the halted CPU's live RSP. Freeing it there returns a page the
 * hardware is still using to the PMM.
 *
 * t->on_cpu is the authoritative answer, and it is honest about the hardware: the
 * owning CPU clears it from scheduler_finish_switch(), which timer_isr.asm calls
 * only AFTER `mov rsp, rax` has moved that CPU onto a different thread's frame. So
 * on_cpu == 0 means "no CPU's RSP is inside this thread's stack", which is exactly
 * the property teardown needs.
 *
 * Termination: a halted exiting thread runs with IF=1, its own LAPIC timer fires
 * within ~1 ms, and a CPU whose run queue is empty always has its private idle
 * thread to switch to (smp_start_scheduling()), so the switch-away cannot be
 * starved. PAUSE keeps the spin from saturating the interconnect. Deliberately
 * NOT called with any lock held (see reap_process).
 *
 * This is a plain relaxed re-read in a loop rather than an atomic load: on x86-64
 * an aligned 4-byte load is already atomic, `volatile` forces the re-read each
 * iteration, and the store side (scheduler_finish_switch) publishes it under
 * scheduler->lock, whose release is a full barrier.
 */
void process_wait_threads_off_cpu(struct process *p)
{
    if (!p) return;

    for (struct thread *t = p->threads; t; t = t->proc_next) {
        /* A process may own several threads (SYS_THREAD_CREATE). Its siblings
         * end at their own next timer tick once exit/kill has requested
         * cancellation, so the reaper also waits for each to be TERMINATED and
         * off the ready queue — freeing a queued thread would leave the
         * scheduler holding a dangling pointer. */
        while (*(volatile int *)&t->on_cpu || *(volatile int *)&t->on_rq ||
               *(volatile thread_state_t *)&t->state != THREAD_TERMINATED) {
            __asm__ volatile ("pause");
        }
    }
}
