/*
 * kernel/proc/procstat.c
 *
 * See procstat.h. Pure aggregation, zero hardware dependency, host-tested.
 */

#include "procstat.h"
#include "thread.h"
#include <stddef.h>

void procstat_fill(struct proc_stat_rec *out, const struct process *p)
{
    if (out == NULL) {
        return;
    }

    /* Zero the whole record first — including the name tail and both uint32s — so
     * every byte that reaches userspace was written by this function. syscall.c
     * reuses one static staging array across calls; without this, a short name
     * would expose the previous caller's bytes. */
    unsigned char *raw = (unsigned char *)out;
    for (unsigned i = 0; i < sizeof(*out); i++) {
        raw[i] = 0;
    }
    out->state = PROC_STATE_EMPTY;

    if (p == NULL) {
        return;
    }

    out->pid  = p->id;
    out->caps = p->caps;
    for (unsigned i = 0; i < PROC_NAME_MAX; i++) {
        out->name[i] = p->name[i];
    }
    out->name[PROC_NAME_MAX - 1] = '\0'; /* p->name is always terminated by
                                          * process_init; belt-and-braces because
                                          * this buffer is copied to userspace. */

    /*
     * One walk of the thread list answers all three questions. Deliberately NOT
     * using p->thread_count: that field is maintained by increment/decrement across
     * process_add_thread and thread_exit, so trusting it would make this report
     * agree with the bookkeeping rather than with the threads. Walking is the
     * measurement.
     */
    int any_running = 0, any_ready = 0, any_blocked = 0;
    uint32_t total = 0;

    for (const struct thread *t = p->threads; t != NULL; t = t->proc_next) {
        total++;
        out->ticks += t->ticks;

        switch (t->state) {
        case THREAD_RUNNING:    any_running = 1; out->threads_live++; break;
        case THREAD_READY:      any_ready   = 1; out->threads_live++; break;
        case THREAD_BLOCKED:    any_blocked = 1; out->threads_live++; break;
        case THREAD_TERMINATED: break; /* zombie: still linked so sys_wait can reap
                                        * its pages (process.c), still counted in
                                        * total and in ticks it really consumed. */
        default: out->threads_live++; break; /* unknown state: count it as live
                                              * rather than silently vanishing. */
        }
    }

    out->threads_total = total;

    if (total == 0) {
        out->state = PROC_STATE_EMPTY;
    } else if (any_running) {
        out->state = PROC_STATE_RUNNING;
    } else if (any_ready) {
        out->state = PROC_STATE_READY;
    } else if (any_blocked) {
        out->state = PROC_STATE_BLOCKED;
    } else {
        out->state = PROC_STATE_ZOMBIE; /* threads existed, none survive */
    }
}
