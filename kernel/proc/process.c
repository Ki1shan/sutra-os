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
    p->id = next_process_id++;
    p->name = name;
    p->threads = NULL;
    p->thread_count = 0;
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
    p->thread_count++;
}

void process_remove_thread(struct process *p, struct thread *t)
{
    struct thread **link = &p->threads;

    while (*link != NULL) {
        if (*link == t) {
            *link = t->proc_next;
            t->proc_next = NULL;
            p->thread_count--;
            return;
        }
        link = &(*link)->proc_next;
    }
    /* Not found: no-op, not an error — see process.h's documented
     * "safe to call on a thread not currently in the list" contract. */
}
