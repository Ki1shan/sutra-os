/*
 * kernel/proc/scheduler.c
 *
 * See scheduler.h. Zero hardware dependency by design.
 */

#include "scheduler.h"
#include "../core/spinlock.h"
#include "thread.h"
#include "../include/cpu_local.h"
#include "../include/spinlock.h"
#include "../include/cpu_local.h"
#include "../include/spinlock.h"
#include "../arch/x86_64/cpu/context.h"
#include <stddef.h>

__attribute__((weak)) void arch_thread_switch(struct thread *next)
{
    (void)next;
}

void scheduler_init(struct scheduler *s)
{
    s->ready_head = NULL;
    s->ready_tail = NULL;
    get_cpu_local()->current = NULL;
    get_cpu_local()->prev = NULL;

    spinlock_t init_lock = SPINLOCK_INIT;
    s->lock = init_lock;
}

/*
 * v0.8 SMP: the single place a thread is linked into the ready queue.
 * Caller MUST hold s->lock.
 *
 * The two guards are the structural half of the "one thread, one CPU"
 * invariant (see thread.h's on_cpu/on_rq comment):
 *   on_rq  — a second enqueue would splice the intrusive `next` list into a
 *            cycle. The pre-SMP code was safe only because every wake path
 *            happened to NULL its waiter slot first; that is caller
 *            discipline, and with several CPUs waking concurrently it is not
 *            something to rely on.
 *   on_cpu — the thread is still live on some CPU's stack. Queueing it would
 *            let a second CPU pick it up and run it there. Its owning CPU
 *            enqueues it itself, from scheduler_finish_switch(), the moment
 *            it is genuinely off that stack.
 */
static void enqueue_locked(struct scheduler *s, struct thread *t)
{
    if (t->on_rq || t->on_cpu) {
        return;
    }
    t->on_rq = 1;
    t->next = NULL;
    if (s->ready_tail == NULL) {
        s->ready_head = t;
        s->ready_tail = t;
    } else {
        s->ready_tail->next = t;
        s->ready_tail = t;
    }
}

/* Caller MUST hold s->lock. Returns NULL if the queue is empty. */
static struct thread *dequeue_locked(struct scheduler *s)
{
    struct thread *t = s->ready_head;
    if (t == NULL) {
        return NULL;
    }
    s->ready_head = t->next;
    if (s->ready_head == NULL) {
        s->ready_tail = NULL; /* queue is now empty */
    }
    t->next = NULL;
    t->on_rq = 0;
    return t;
}

void scheduler_enqueue(struct scheduler *s, struct thread *t)
{
    uint64_t flags = spin_lock_irqsave(&s->lock);
    enqueue_locked(s, t);
    spin_unlock_irqrestore(&s->lock, flags);
}

/*
 * v0.8 SMP: the preemptive path's picker. Unlike scheduler_pick_next()
 * below it does NOT re-queue the outgoing thread — that would publish a
 * thread whose kernel stack this CPU is still standing on, and a second CPU
 * would then iretq onto it and both would push to the same stack. The
 * outgoing thread is stashed in cpu->prev and handed over later by
 * scheduler_finish_switch(), once RSP has actually moved.
 *
 * Falls back to this CPU's private idle thread when the shared queue is
 * empty, so a CPU always has a safe place to go. The idle thread is never
 * queued, so no other CPU can take it.
 */
struct thread *scheduler_pick_next_preempt(struct scheduler *s)
{
    struct cpu_local *cpu = get_cpu_local();

    uint64_t flags = spin_lock_irqsave(&s->lock);

    struct thread *next = dequeue_locked(s);
    if (next == NULL) {
        next = cpu->idle;
        if (next == NULL || next == cpu->current) {
            /* Either idle threads do not exist yet (the boot ticks before
             * smp_start_scheduling()) or we are already running idle and
             * there is still nothing to do: stay put rather than "switch"
             * to ourselves, which would clear on_cpu on a live thread. */
            spin_unlock_irqrestore(&s->lock, flags);
            return NULL;
        }
    }

    next->state = THREAD_RUNNING;
    next->on_cpu = 1;
    cpu->prev = cpu->current;
    cpu->current = next;

    spin_unlock_irqrestore(&s->lock, flags);
    return next;
}

/*
 * v0.8 SMP: the second half of a preemptive switch, called once this CPU is
 * standing on the INCOMING thread's frame (timer_isr.asm, right after
 * `mov rsp, rax`). Only now is the outgoing thread's kernel stack genuinely
 * free, so only now may it become visible to the other CPUs. Same reason and
 * same placement as Linux's finish_task_switch().
 */
void scheduler_finish_switch(struct scheduler *s, struct thread *prev)
{
    struct cpu_local *cpu = get_cpu_local();

    if (s == NULL || prev == NULL || prev == cpu->current) {
        return; /* nothing was switched away from */
    }

    uint64_t flags = spin_lock_irqsave(&s->lock);
    prev->on_cpu = 0; /* released: this CPU is off prev's stack */
    /* The per-CPU idle thread is deliberately never queued — see
     * scheduler_pick_next_preempt(). Everything else that is still runnable
     * goes back on the queue for any CPU to pick up. A BLOCKED or TERMINATED
     * prev is left off, exactly as before. */
    if (prev != cpu->idle && prev->state == THREAD_READY) {
        enqueue_locked(s, prev);
    }
    spin_unlock_irqrestore(&s->lock, flags);
}

/*
 * COOPERATIVE picker (ret-based context_switch). Single-CPU only, by
 * construction and by enforcement: its callers are the boot-time selftests
 * (ipc_selftest / the v0.3 acceptance paths), which all run on the BSP
 * before smp_start_scheduling() releases the other CPUs, plus the host unit
 * tests. It re-queues the outgoing thread BEFORE the switch, which is
 * exactly the publish-too-early hazard scheduler_pick_next_preempt() exists
 * to avoid — safe here only because no other CPU is scheduling yet.
 *
 * ponytail: not worth unifying the two mechanisms. They save different
 * register sets to different fields (context.rsp vs preempt_rsp) and only
 * the preemptive one can carry a ring-3 thread; merging them buys nothing
 * and risks the one path the whole OS actually runs on.
 */
struct thread *scheduler_pick_next(struct scheduler *s)
{
    if (get_cpu_local()->current != NULL && get_cpu_local()->current->state == THREAD_READY) {
        scheduler_enqueue(s, get_cpu_local()->current);
    }

    uint64_t flags = spin_lock_irqsave(&s->lock);
    struct thread *next = dequeue_locked(s);
    if (next == NULL) {
        spin_unlock_irqrestore(&s->lock, flags);
        get_cpu_local()->current = NULL;
        return NULL; /* nothing runnable */
    }
    spin_unlock_irqrestore(&s->lock, flags);

    next->state = THREAD_RUNNING;
    get_cpu_local()->current = next;
    return next;
}

void scheduler_yield(struct scheduler *s)
{
    struct thread *me = get_cpu_local()->current;

    if (me == NULL) {
        return; /* nothing is currently running — nothing meaningful to yield from */
    }

    me->state = THREAD_READY; /* voluntary continuation, not a block/exit */

    struct thread *next = scheduler_pick_next(s);
    if (next == NULL) {
        /* Ready queue was empty even after re-enqueueing `me` — should
         * be unreachable (re-enqueueing `me` guarantees at least one
         * ready thread), but handled defensively rather than assumed
         * impossible. `me` is still THREAD_READY and still get_cpu_local()->current
         * in this case, since scheduler_pick_next() only updates
         * get_cpu_local()->current when it actually finds something to return. */
        return;
    }

    arch_thread_switch(next);
    context_switch(&me->context, &next->context);

    /* Execution resumes HERE the next time some other thread yields
     * back around to `me` — this is not dead code, it's the normal
     * "I've been rescheduled" continuation point. */
}

void scheduler_thread_exit(struct scheduler *s)
{
    struct thread *me = get_cpu_local()->current;

    if (me == NULL) {
        return; /* nothing currently running to exit */
    }

    thread_exit(me); /* THREAD_TERMINATED; left linked in the owner as a zombie (see process.c) */

    struct thread *next = scheduler_pick_next(s);
    if (next == NULL) {
        /* No thread left ready — see this function's header comment:
         * the caller must handle this case, this function has no
         * fallback context to switch to. */
        return;
    }

    arch_thread_switch(next);
    context_switch(&me->context, &next->context);
    /* UNREACHABLE in a correct program: `me` is THREAD_TERMINATED and
     * scheduler_pick_next() never returns a terminated thread, so
     * nothing will ever switch back into this exact call site again.
     * If execution ever resumes past this line, something upstream is
     * broken. */
}

void scheduler_block(struct scheduler *s)
{
    struct thread *me = get_cpu_local()->current;

    if (me == NULL) {
        return; /* nothing is currently running — nothing to block */
    }

    /*
     * Mark the running thread BLOCKED *before* picking the next one. This is
     * the whole trick that reuses scheduler_pick_next()'s existing re-enqueue
     * rule: that function only re-enqueues the outgoing thread if it is still
     * THREAD_READY (a voluntary yield). A BLOCKED thread therefore naturally
     * falls off the ready queue — it will not run again until scheduler_unblock()
     * puts it back. The ready queue thus keeps holding only THREAD_READY threads
     * (thread.h's stated invariant), never BLOCKED ones.
     */
    me->state = THREAD_BLOCKED;

    struct thread *next = scheduler_pick_next(s);
    if (next == NULL) {
        /* No other runnable thread: blocking now would deadlock the whole
         * system (nobody left to wake us). Defensive, and unreachable in a
         * correct program — a thread only blocks waiting on another thread that
         * is, by construction, still runnable. Restore consistent state (we are
         * in fact still the running thread) rather than switch into nothing, so
         * the invariant "get_cpu_local()->current is the RUNNING thread" is never violated. */
        me->state = THREAD_RUNNING;
        get_cpu_local()->current = me;
        return;
    }

    arch_thread_switch(next);
    context_switch(&me->context, &next->context);

    /* Execution resumes HERE once scheduler_unblock() has re-queued `me` and
     * the scheduler later picks it again — the "I've been woken" continuation
     * point. Its caller (ipc_recv/ipc_send) re-checks its wait condition. */
}

void scheduler_unblock(struct scheduler *s, struct thread *t)
{
    if (t == NULL) {
        return;
    }

    /*
     * Wake a BLOCKED thread by marking it READY and making it eligible again.
     *
     * v0.8 SMP: the state store and the enqueue happen together under
     * s->lock, which is the same lock scheduler_finish_switch() takes — and
     * that serialization is what closes the lost-wakeup window. The waker and
     * the sleeper's own CPU race for the lock, and either order is correct:
     *
     *   waker first   -> t is still on_cpu, so enqueue_locked() declines and
     *                    the sleeper's own CPU enqueues it at its next tick,
     *                    where it now observes state == THREAD_READY.
     *   sleeper first -> finish_switch sees t still BLOCKED, leaves it off the
     *                    queue and clears on_cpu; the waker then finds
     *                    on_cpu == 0 and queues it directly.
     *
     * Either way the wakeup lands exactly once. Enqueueing unconditionally
     * (the pre-SMP behaviour) would put a thread that is still live on
     * another CPU's stack onto the shared queue.
     */
    uint64_t flags = spin_lock_irqsave(&s->lock);
    t->state = THREAD_READY;
    enqueue_locked(s, t); /* no-op while t is on_rq or still on_cpu */
    spin_unlock_irqrestore(&s->lock, flags);
}
