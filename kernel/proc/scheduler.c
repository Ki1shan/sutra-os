/*
 * kernel/proc/scheduler.c
 *
 * See scheduler.h. Zero hardware dependency by design.
 */

#include "scheduler.h"
#include "thread.h"
#include "../arch/x86_64/cpu/context.h"
#include <stddef.h>

void scheduler_init(struct scheduler *s)
{
    s->ready_head = NULL;
    s->ready_tail = NULL;
    s->current = NULL;
}

void scheduler_enqueue(struct scheduler *s, struct thread *t)
{
    t->next = NULL;

    if (s->ready_tail == NULL) {
        /* Queue was empty. */
        s->ready_head = t;
        s->ready_tail = t;
    } else {
        s->ready_tail->next = t;
        s->ready_tail = t;
    }
}

struct thread *scheduler_pick_next(struct scheduler *s)
{
    /* Re-enqueue the outgoing thread first, if it yielded voluntarily
     * rather than blocking/terminating — this is what makes the
     * scheduling round-robin rather than "run head, then stop." */
    if (s->current != NULL && s->current->state == THREAD_READY) {
        scheduler_enqueue(s, s->current);
    }

    if (s->ready_head == NULL) {
        s->current = NULL;
        return NULL; /* nothing runnable */
    }

    struct thread *next = s->ready_head;
    s->ready_head = next->next;
    if (s->ready_head == NULL) {
        s->ready_tail = NULL; /* queue is now empty */
    }
    next->next = NULL;

    next->state = THREAD_RUNNING;
    s->current = next;
    return next;
}

void scheduler_yield(struct scheduler *s)
{
    struct thread *me = s->current;

    if (me == NULL) {
        return; /* nothing is currently running — nothing meaningful to yield from */
    }

    me->state = THREAD_READY; /* voluntary continuation, not a block/exit */

    struct thread *next = scheduler_pick_next(s);
    if (next == NULL) {
        /* Ready queue was empty even after re-enqueueing `me` — should
         * be unreachable (re-enqueueing `me` guarantees at least one
         * ready thread), but handled defensively rather than assumed
         * impossible. `me` is still THREAD_READY and still s->current
         * in this case, since scheduler_pick_next() only updates
         * s->current when it actually finds something to return. */
        return;
    }

    context_switch(&me->context, &next->context);

    /* Execution resumes HERE the next time some other thread yields
     * back around to `me` — this is not dead code, it's the normal
     * "I've been rescheduled" continuation point. */
}

void scheduler_thread_exit(struct scheduler *s)
{
    struct thread *me = s->current;

    if (me == NULL) {
        return; /* nothing currently running to exit */
    }

    thread_exit(me); /* THREAD_TERMINATED, unlinked from owning process */

    struct thread *next = scheduler_pick_next(s);
    if (next == NULL) {
        /* No thread left ready — see this function's header comment:
         * the caller must handle this case, this function has no
         * fallback context to switch to. */
        return;
    }

    context_switch(&me->context, &next->context);
    /* UNREACHABLE in a correct program: `me` is THREAD_TERMINATED and
     * scheduler_pick_next() never returns a terminated thread, so
     * nothing will ever switch back into this exact call site again.
     * If execution ever resumes past this line, something upstream is
     * broken. */
}
