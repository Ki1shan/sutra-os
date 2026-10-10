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

/*
 * Storage for a process's name, INCLUDING the NUL. Sized to hold any path the
 * loader can actually open: FAT16 root-only 8.3 means at most "/NAMEXXXX.EXT" —
 * 1 + 12 = 13 characters. 16 keeps the struct field aligned and leaves room.
 */
#define PROC_NAME_MAX 16u

struct process {
    uint64_t id;
    /*
     * v0.8 Phase 7: COPIED, not aliased. It used to be a `const char *` the
     * caller had to keep alive, and sys_spawn (syscall.c) passed its own 128-byte
     * STACK buffer — so every spawned process's name was a dangling pointer the
     * moment that syscall returned. Nothing dereferenced it, which is the only
     * reason it never corrupted anything; SYS_PROC_STAT is the first reader, so
     * the lifetime is fixed at the root rather than worked around at the reader.
     * Still debug/report-only: never parsed, never used for any decision.
     */
    char name[PROC_NAME_MAX];
    struct thread *threads; /* head of this process's owned-thread list (intrusive, via thread->proc_next — NOT thread->next, which is the scheduler's ready-queue field; see thread.h) */
    uint64_t thread_count;
    uint64_t cr3; /* physical address of the PML4 */
    uint64_t caps; /* v0.8 capability bitmask (kernel/security/capability.h). The authority this process holds; the syscall dispatcher denies (-EPERM) + audits any syscall whose required capability is not set here. Set to 0 (least privilege) by process_init; granted by kernel_main (INIT -> CAP_ALL) or sys_spawn (policy & parent). */
    struct process *parent; /* only this process may request child cancellation */
    volatile uint32_t cancel_requested;
    int32_t cancel_code;
    /*
     * v0.8 desktop: demand-paged BSS window [demand_lo, demand_hi), page-aligned.
     * elf_load records the pure-BSS tail of a PT_LOAD segment (pages beyond
     * p_filesz) here instead of eagerly committing a physical frame per page, so a
     * large .bss (the AI service's ~591MB qwen buffers) loads without OOM and is
     * backed by RAM only as pages are actually touched — the model loads like any
     * local process and stays resident boot→shutdown. vmm_service_page_fault
     * alloc+zero+maps a page on a ring-3 fault landing in this window. Both 0 when
     * the process declares no demand region (nothing is demand-paged by default).
     */
    uint64_t demand_lo;
    uint64_t demand_hi;
};

/*
 * Assigns the next unique process ID, COPIES up to PROC_NAME_MAX-1 bytes of
 * name into the struct (always NUL-terminated; a longer name is truncated, not
 * rejected — it is a report-only field and truncating it must never fail a
 * spawn), and initializes an empty thread list. A NULL name yields "".
 * caps starts at 0: least privilege, granted explicitly by the caller.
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
 * v0.6: DELIBERATELY a no-op (see process.c). thread_exit() calls this when a
 * thread terminates, but the thread is intentionally LEFT linked in the owner's
 * thread list as a zombie so process_teardown() can later find it and reclaim
 * its kernel stack + thread-struct page. thread_count is decremented by
 * thread_exit(), not here. (An earlier revision of this comment claimed it
 * "unlinks" the thread — that was never what the implementation did.)
 */
void process_remove_thread(struct process *p, struct thread *t);

struct scheduler;
int process_spawn(struct process *p, const char *path, struct scheduler *s);

/*
 * The inverse of process_spawn(): reclaim every physical page the process owns —
 * each owned (now-terminated) thread's kernel stack and thread-struct page, then
 * the whole user address space via vmm_destroy_address_space() (ELF pages, user
 * stack, page tables, PML4). Precondition: every owned thread is TERMINATED and
 * off-CPU, and the caller runs in a different address space (the reaper, on the
 * waiting parent thread — see sys_wait). Does NOT free the process struct itself
 * (the caller owns that allocation). Defined in spawn.c beside process_spawn so
 * the allocate/free pair stays in lockstep.
 */
void process_teardown(struct process *p);

/*
 * v0.8 SMP: block until process_teardown()'s "every owned thread is off-CPU"
 * precondition is a MEASURED fact rather than an assumption. Spins on each owned
 * thread's on_cpu flag (thread.h), which the owning CPU clears only from
 * scheduler_finish_switch() — i.e. after that CPU's RSP has already moved to a
 * different thread's frame. Call it immediately before process_teardown() from any
 * reaper that does not itself own the threads (sys_wait's reap_process); on one CPU
 * this returned instantly, on N CPUs it is what stops the reaper from freeing a
 * kernel stack another CPU is still halted on. Must NOT be called holding a lock
 * the switching-away CPU could need. See process.c for why it terminates.
 */
void process_wait_threads_off_cpu(struct process *p);

#endif /* BUDDY_PROCESS_H */
