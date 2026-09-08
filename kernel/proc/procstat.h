/*
 * kernel/proc/procstat.h
 *
 * v0.8 Phase 7: the process-table snapshot record, and the pure arithmetic that
 * derives one from a live `struct process`.
 *
 * WHY THIS FILE EXISTS SEPARATELY FROM syscall.c
 * ----------------------------------------------
 * SYS_PROC_STAT is the first syscall that reports the kernel's own state to the AI
 * path, so the numbers it produces are the numbers a model will reason about. If
 * they are wrong, SUTRA lies about itself. Everything derivable without hardware
 * therefore lives here, pure and host-tested (tests/kernel/test_procstat.c), and
 * syscall.c keeps only what it alone can do: hold proc_lock, iterate its own
 * g_processes[] table, and copy_to_user the result.
 *
 * EVERY FIELD IS A MEASUREMENT, NOT AN ESTIMATE
 * ---------------------------------------------
 * ticks is the sum of thread->ticks, each incremented by the CPU that took a
 * preemption tick on that thread (timer_preempt.c). If the preemption timer never
 * ran, the answer is 0 — not an interpolation from anything else. state is derived
 * from the actual thread_state_t values in the owner's thread list, not from a
 * separately maintained process-level flag that could drift out of agreement with
 * the threads it claims to describe.
 *
 * Zero hardware dependency by design (ADR-0008), like process.c and thread.c.
 */

#ifndef BUDDY_PROCSTAT_H
#define BUDDY_PROCSTAT_H

#include <stdint.h>
#include "process.h"

/*
 * Process-level state, derived from the owned threads. Ordered by the priority the
 * derivation applies (see procstat_fill): a process is RUNNING if ANY thread is on
 * a CPU, and only ZOMBIE once every thread it ever had has terminated.
 *
 * These values are part of the userspace ABI (SYS_PROC_STAT copies them out), so
 * they are explicit numbers and new states must be appended, never renumbered.
 */
#define PROC_STATE_EMPTY   0u /* linked no threads yet — created, not yet running */
#define PROC_STATE_RUNNING 1u /* at least one owned thread is THREAD_RUNNING */
#define PROC_STATE_READY   2u /* none running, at least one THREAD_READY */
#define PROC_STATE_BLOCKED 3u /* none running or ready, at least one THREAD_BLOCKED */
#define PROC_STATE_ZOMBIE  4u /* had threads, every one of them TERMINATED */

/*
 * One row of the process table, exactly as it reaches userspace.
 *
 * Layout is fixed and must stay so: uint64 fields first, then the two uint32s as a
 * pair, then the name. That is 4*8 + 2*4 + 16 = 56 bytes with no padding holes and
 * no trailing padding on x86-64, which is why the host test can check sizeof()
 * against a literal and why the kernel and the userspace reader (user/ai_exec.c)
 * agree without a packing attribute.
 */
struct proc_stat_rec {
    uint64_t pid;          /* process id (== index into syscall.c's g_processes[]) */
    uint64_t ticks;        /* REAL summed preemption ticks over EVERY owned thread,
                            * terminated ones included: that CPU time was spent. */
    uint64_t caps;         /* capability bitmask actually held (capability.h) */
    uint64_t threads_live; /* owned threads not in THREAD_TERMINATED */
    uint32_t state;        /* PROC_STATE_* above, derived from the thread list */
    uint32_t threads_total;/* every thread ever linked, zombies included */
    char     name[PROC_NAME_MAX]; /* report-only, NUL-terminated, never parsed */
};

#define PROC_STAT_REC_SIZE 56u /* asserted against sizeof() in test_procstat.c */

/* And asserted HERE too, so a field added to the struct without updating the
 * constant is a compile error in the kernel build as well as in the host test —
 * this number is the ABI userspace strides the array with (user/ai_exec.c). */
_Static_assert(sizeof(struct proc_stat_rec) == PROC_STAT_REC_SIZE,
               "proc_stat_rec layout changed: update PROC_STAT_REC_SIZE and the "
               "userspace reader in user/ai_exec.c together");

/*
 * Derive one record from a live process. Pure: reads only *p and its thread list,
 * writes only *out, takes no lock and touches no hardware. The CALLER must already
 * hold whatever lock protects the thread list (proc_lock in syscall.c) — this
 * function cannot acquire it without dragging spinlock.h into host tests, and the
 * one real caller holds it for the whole table walk anyway.
 *
 * Zeroes *out first, so a truncated or empty process still produces a fully
 * defined record rather than leaking whatever the staging buffer last held toward
 * userspace. NULL out is a no-op; NULL p yields an all-zero PROC_STATE_EMPTY row.
 */
void procstat_fill(struct proc_stat_rec *out, const struct process *p);

#endif /* BUDDY_PROCSTAT_H */
