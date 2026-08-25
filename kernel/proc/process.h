/*
 * kernel/proc/process.h
 *
 * Process: an address-space + thread-list container. v0.3 deliberately
 * does NOT give processes real address-space isolation — there is no
 * ring 3 / kernel-user boundary yet (that's v0.4), so building per-
 * process page tables now would be functionality with no requirement
 * behind it yet. In v0.3, a process is a bookkeeping/ownership grouping
 * for threads; the thread (thread.h) is the actual scheduled unit.
 *
 * Zero hardware dependency, host-testable, same pattern as thread.h.
 */

#ifndef BUDDY_PROCESS_H
#define BUDDY_PROCESS_H

#include <stdint.h>

struct thread; /* forward-declared — see thread.h; avoids a circular include */

struct process {
    uint64_t id;
    const char *name; /* debug-only, never parsed/interpreted */
    struct thread *threads; /* head of this process's owned-thread list (intrusive, via thread->proc_next — NOT thread->next, which is the scheduler's ready-queue field; see thread.h) */
    uint64_t thread_count;
};

/*
 * Assigns the next unique process ID, stores name (NOT copied — caller
 * must keep it valid for the process's lifetime; v0.3 has no dynamic
 * string storage and no reason to add one for a debug-only field),
 * initializes an empty thread list.
 */
void process_init(struct process *p, const char *name);

/*
 * Links a thread into a process's thread list. Called by thread_init()
 * — not usually called directly, but kept as its own function (rather
 * than inlined into thread_init()) so process.c owns all of the thread-
 * list linked-list logic in one place.
 */
void process_add_thread(struct process *p, struct thread *t);

/*
 * Unlinks a thread from a process's thread list. Called by
 * thread_exit(). Safe to call on a thread not currently in the list
 * (no-op) — mirrors the PMM's "ignore invalid input rather than corrupt
 * state" philosophy (ADR-0009) at the process/thread level.
 */
void process_remove_thread(struct process *p, struct thread *t);

#endif /* BUDDY_PROCESS_H */
