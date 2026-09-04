/*
 * kernel/proc/scheduler.h
 *
 * Round-robin scheduler over a single ready queue, no priorities — the
 * simplest correct thing per the v0.3 plan. Deliberately split from the
 * actual context switch (Stage C, kernel/arch/x86_64/cpu/context_switch.asm):
 * this file only decides WHICH thread runs next; it never touches CPU
 * state directly. scheduler_pick_next() returns a struct thread* for
 * the caller (Stage D's yield()) to hand to context_switch().
 *
 * Zero hardware dependency, host-testable — same pattern as thread.h/
 * process.h.
 */

#ifndef BUDDY_SCHEDULER_H
#define BUDDY_SCHEDULER_H

#include "../include/spinlock.h"

struct thread; /* forward-declared — see thread.h */

struct scheduler {
    struct thread *ready_head; /* FIFO queue front: next thread to run */
    struct thread *ready_tail; /* FIFO queue back: where new entries are appended */
    struct thread *current;    /* UNUSED since per-CPU state landed: the running thread is get_cpu_local()->current, because with real SMP there is one per CPU. Kept only so the struct layout stays stable for the host tests that zero-init it. */
    spinlock_t lock;           /* guards ready_head/ready_tail AND every thread's on_rq/on_cpu — one lock, taken irqsave so a holder cannot be preempted into a self-deadlock by its own timer */
};

/*
 * v0.8 SMP: ONE lock-protected global ready queue shared by every CPU. Each
 * CPU pulls its own work from it on its own LAPIC tick, so all N CPUs really
 * do schedule (that is the property this design exists to provide), while the
 * single lock is what keeps the queue and the per-thread ownership flags
 * consistent under genuine concurrency.
 *
 * ponytail: one global runqueue lock is the scalability ceiling here. It is
 * correct at any CPU count but serializes the pick, so at high core counts
 * the upgrade is per-CPU runqueues plus work stealing (and then a per-CPU
 * lock ordering discipline). Not built now: nothing in this OS is
 * throughput-bound, and per-CPU queues would add the load-balancing surface
 * without changing a single correctness property below.
 */

void scheduler_init(struct scheduler *s);

/*
 * Appends a thread to the back of the ready queue. Caller's
 * responsibility to have already set t->state = THREAD_READY (this
 * function does not change thread state — separating "is this thread
 * runnable" from "is this thread currently queued" keeps the state
 * machine's ownership in thread.c/thread.h, not split across two
 * files).
 */
void scheduler_enqueue(struct scheduler *s, struct thread *t);

/*
 * Round-robin core: if a thread is currently running (s->current) and
 * is still THREAD_READY (i.e. it yielded voluntarily rather than
 * blocking or terminating), re-enqueues it at the tail BEFORE picking
 * the new head. Then dequeues the new front of the queue, marks it
 * THREAD_RUNNING, sets it as s->current, and returns it.
 *
 * Returns NULL if the ready queue is empty (no thread to switch to) —
 * callers must handle this (v0.3's runtime acceptance test always keeps
 * at least one thread ready, so this is a defensive case, not the
 * expected path).
 *
 * Does NOT call context_switch() — this function is pure scheduling
 * decision-making, testable with zero hardware dependency. Stage D's
 * yield() is what combines this with the actual switch.
 */
struct thread *scheduler_pick_next(struct scheduler *s);

/*
 * v0.8 SMP: the PREEMPTIVE path's picker, called from every CPU's LAPIC-timer
 * ISR (timer_preempt.c). Two differences from scheduler_pick_next() above,
 * both load-bearing under real concurrency:
 *
 *  1. It does NOT re-queue the outgoing thread. That thread's kernel stack is
 *     still the stack this CPU is executing on, so making it visible to the
 *     other CPUs here would let a second CPU iretq onto it and push to the
 *     same stack. The outgoing thread is parked in get_cpu_local()->prev and
 *     published later by scheduler_finish_switch().
 *  2. When the shared queue is empty it returns this CPU's own idle thread
 *     rather than NULL, so a CPU with nothing to do always has a safe place
 *     to go — critical because a CPU that stays on a blocked or dying
 *     thread's stack is a CPU that can never release it.
 *
 * Sets next->state = THREAD_RUNNING, next->on_cpu = 1,
 * get_cpu_local()->{prev,current}. Returns NULL only before idle threads
 * exist (the boot ticks) or when this CPU is already on idle and the queue is
 * still empty — in both cases the caller resumes whoever it interrupted.
 */
struct thread *scheduler_pick_next_preempt(struct scheduler *s);

/*
 * v0.8 SMP: completes a preemptive switch. MUST be called only once this CPU
 * has left `prev`'s kernel stack — i.e. from timer_isr.asm after `mov rsp,
 * rax`, never from inside the decide function. Clears prev->on_cpu and, if
 * prev is still runnable (and is not this CPU's private idle thread),
 * re-queues it for any CPU to pick up.
 *
 * This is the exact point where a thread stops being owned by one CPU, so it
 * is also the point that resolves every wake/reap race: scheduler_unblock()
 * and reap_process() both key off on_cpu, and both take (or spin on) the same
 * lock this function takes.
 */
void scheduler_finish_switch(struct scheduler *s, struct thread *prev);

/*
 * v0.3 Stage D: the actual glue between scheduling and context
 * switching. The currently-running thread (s->current) voluntarily
 * yields: its state is set to THREAD_READY (this, not
 * scheduler_pick_next(), is what marks a switch as voluntary rather
 * than a block or exit — see scheduler_pick_next()'s own comment),
 * then the scheduler decides what runs next, then control actually
 * transfers via context_switch() (context.h).
 *
 * Depends on context_switch() being linked in — for the real kernel,
 * that's kernel/arch/x86_64/cpu/context_switch.asm; for host tests,
 * tests/kernel/context_switch_host_verify.S (same symbol, see its
 * header comment for why that's safe). scheduler.c itself gains this
 * one hardware-adjacent dependency here — everything else in this file
 * remains pure data-structure logic, same as scheduler_pick_next().
 *
 * If the ready queue is empty when this is called (scheduler_pick_next
 * returns NULL), this is a no-op: there is nothing to switch to, so the
 * caller simply continues running. v0.3's runtime acceptance test never
 * hits this path (it always keeps at least one thread ready until all
 * are deliberately finished), but a defensive check here is cheap and
 * prevents a NULL dereference if a future caller ever does hit it.
 */
void scheduler_yield(struct scheduler *s);

/*
 * Architecture-specific thread switch hook. Defined weakly in scheduler.c
 * as a no-op so host tests link without change, but overridden strongly by
 * the architecture (e.g. x86_64 vmm.c) to switch CR3 and update TSS.RSP0
 * for Address Space Isolation. Called right before the cooperative switch,
 * and also inside the preemptive switch.
 */
void arch_thread_switch(struct thread *next);

/*
 * v0.3 Stage D: the exit counterpart to scheduler_yield(). The
 * currently-running thread (s->current) is finished — thread_exit()
 * (thread.h) marks it THREAD_TERMINATED and unlinks it from its owning
 * process — then the scheduler picks whoever's next and switches to
 * them. Deliberately NOT the same function as scheduler_yield(): that
 * one unconditionally sets the outgoing thread back to THREAD_READY
 * (voluntary continuation); this one must not, since a terminated
 * thread must never be re-enqueued (see scheduler_pick_next()'s own
 * re-enqueue condition, and the regression test that exists specifically
 * to prevent that: tests/kernel/test_scheduler.c's
 * test_scheduler_terminated_thread_not_requeued).
 *
 * Does NOT call thread_destroy() / free the thread's kernel stack — see
 * thread.h: destroying a thread's stack while that thread's own code is
 * still the one executing (which it is, right up until the
 * context_switch() call inside this function) would free memory out
 * from under the very stack currently in use. Stack reclamation is a
 * separate concern, safe only once a thread is confirmed off-CPU —
 * left as a caller/future responsibility, not solved here.
 *
 * If nothing else is ready (scheduler_pick_next() returns NULL), this
 * function returns without switching anywhere — it has no notion of a
 * "main" or "idle" context to fall back to, only of scheduler-registered
 * threads. The caller (typically the exiting thread's own entry
 * function) is responsible for handling that case, e.g. by switching to
 * a known-good context itself. See the v0.3 runtime acceptance test for
 * the pattern.
 */
void scheduler_thread_exit(struct scheduler *s);

/*
 * v0.4 F-E: block the currently-running thread. Marks s->current
 * THREAD_BLOCKED and context-switches to the next ready thread; the blocked
 * thread is NOT re-enqueued (that is scheduler_unblock()'s job), so it will not
 * run again until something explicitly wakes it. Returns to its caller only
 * once the thread has been unblocked and rescheduled — so a caller waiting on a
 * condition (e.g. ipc_recv() on an empty channel) blocks here and re-checks the
 * condition on return.
 *
 * This is the missing counterpart to scheduler_yield(): yield keeps the
 * outgoing thread runnable (THREAD_READY), block does not. It is what makes a
 * real blocking primitive — the first user is kernel/ipc/channel.c.
 *
 * Same context_switch() dependency as scheduler_yield(): the real kernel links
 * context_switch.asm, host tests the twin. If no other thread is ready this is
 * a defensive no-op (a genuine deadlock in a correct program), documented in
 * scheduler.c.
 */
void scheduler_block(struct scheduler *s);

/*
 * v0.4 F-E: make a previously-blocked thread runnable again. Marks `t`
 * THREAD_READY and appends it to the ready queue. Does NOT switch to it — the
 * caller (typically a thread that just satisfied `t`'s wait condition) keeps
 * running until it next reaches the scheduler. Precondition: `t` was blocked
 * (via scheduler_block()) and is not already on the ready queue.
 */
void scheduler_unblock(struct scheduler *s, struct thread *t);

#endif /* BUDDY_SCHEDULER_H */
