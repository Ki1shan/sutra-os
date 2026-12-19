/*
 * kernel/proc/thread.h
 *
 * Thread: the actual unit the scheduler runs. A process (process.h) is
 * just a container/grouping for one or more threads — see ADR (v0.3)
 * for why v0.3 treats threads, not processes, as the scheduling
 * primitive, and why that's a deliberate simplification given v0.3 has
 * no ring 3 / kernel-user boundary yet (that's v0.4).
 *
 * Deliberately minimal, matching v0.3's Stage A scope: this file has
 * ZERO hardware dependency (no serial.h, no inline asm, no PMM calls)
 * so it can be host-compiled and unit-tested exactly like
 * kernel/mm/pmm.c always has been — see tests/kernel/test_scheduler.c.
 * Stage B wires in real PMM-backed kernel stacks; this stage's
 * thread_create() takes a caller-supplied stack region instead, so the
 * data-structure logic can be verified independent of any hardware
 * dependency.
 */

#ifndef BUDDY_THREAD_H
#define BUDDY_THREAD_H

#include <stdint.h>
#include "../arch/x86_64/cpu/context.h"

/*
 * Minimal state set per the v0.3 plan — no priority levels, no
 * sub-states. THREAD_RUNNING means "currently the CPU's active thread,"
 * not merely "runnable" (that's THREAD_READY) — the scheduler's ready
 * queue only ever holds THREAD_READY threads, never THREAD_RUNNING or
 * THREAD_BLOCKED ones.
 */
typedef enum {
    THREAD_READY,
    THREAD_RUNNING,
    THREAD_BLOCKED,
    THREAD_TERMINATED
} thread_state_t;

struct process; /* forward-declared — see process.h; avoids a circular include */

struct thread {
    uint64_t id;
    thread_state_t state;
    struct cpu_context context;

    /*
     * Stage A: caller-supplied (e.g. a host test's own buffer, or a
     * fixed static array for early kernel testing before Stage B).
     * Stage B: PMM-allocated, and thread_destroy() becomes responsible
     * for freeing it via physical_page_free(). Kept as plain fields
     * here regardless of stage — only WHO allocates/frees them changes,
     * not the struct shape.
     */
    void *stack_base;
    uint64_t stack_size;

    struct process *owner;

    /*
     * Intrusive singly-linked list pointer used ONLY by the scheduler's
     * ready queue (scheduler.h) — mutated on every enqueue/dequeue.
     *
     * A separate proc_next field exists below for the owning process's
     * thread list, and this is NOT incidental duplication: an earlier
     * version of this file shared a single `next` field between both
     * lists, reasoning that a thread is "never in both simultaneously."
     * That reasoning was wrong, proven by a real, reproduced bug (see
     * tests/kernel/test_scheduler_integration.c and its ADR): the
     * process list must stay valid for a thread's ENTIRE lifetime
     * (creation to exit), while the ready queue's link field gets
     * overwritten repeatedly DURING that same lifetime, every time the
     * thread is scheduled. Sharing one field meant every scheduling
     * decision silently corrupted the process's list structure
     * underneath it. Two fields, one per list, is the actual minimal
     * correct design — not premature abstraction.
     */
    struct thread *next;

    /* Intrusive singly-linked list pointer used ONLY by the owning
     * process's thread list (process.h) — see the comment on `next`
     * above for why this needs to be a separate field. */
    struct thread *proc_next;

    /*
     * v0.3 Stage F: the PREEMPTIVE switch mechanism's saved stack
     * pointer — genuinely separate from context.rsp (cooperative
     * mechanism), never read or written by context_switch() or
     * anything in Stage C/D. Points at a full-register interrupt-frame
     * (all GPRs + RFLAGS/CS/RIP, NOT just the 7 callee-saved fields
     * cpu_context holds) saved on this thread's own stack — either by
     * kernel/arch/x86_64/cpu/timer_isr.asm when this thread was
     * preempted mid-execution, or synthesized once at creation time by
     * thread_prepare_preemptive_entry() below, so a thread is always
     * switchable via this mechanism from the moment it's created,
     * without needing a separate "first run is special" case.
     *
     * A thread's context.rsp and preempt_rsp are NEVER meant to be used
     * to resume the SAME suspension — they represent two genuinely
     * different mechanisms (voluntary call-boundary yield vs.
     * asynchronous interrupt), each internally consistent, deliberately
     * not unified. v0.3's own runtime tests exercise them separately
     * (test_scheduler_integration.c: cooperative only;
     * test_timer_preempt.c: preemptive only) rather than mixing both on
     * the same threads within a single scenario — see the Stage F ADR
     * for why that mixed case is explicitly deferred, not solved here.
     */
    uint64_t preempt_rsp;

    /* v0.6 Address Space Isolation - Ring 3 bootstrap state */
    uint64_t user_entry;
    uint64_t user_stack;

    /*
     * v0.8 SMP ownership flags. Both are mutated ONLY while holding
     * scheduler->lock, and the pair is what makes "one thread runs on at
     * most one CPU" a structural property instead of a caller-discipline
     * convention:
     *
     *   on_cpu  1 from the moment a CPU makes this thread its ->current
     *           until that CPU has physically left this thread's kernel
     *           stack (scheduler_finish_switch(), reached from
     *           timer_isr.asm AFTER `mov rsp, rax`). While set, no other
     *           CPU may queue or run the thread, and reap_process() must
     *           not free its stack.
     *   on_rq   1 exactly while the thread is linked into the ready queue.
     *           Checked before every enqueue: a double enqueue would splice
     *           the intrusive `next` list into a cycle, which the old
     *           uniprocessor code avoided only because each wake path
     *           happened to clear its waiter slot first.
     *
     * The two are mutually exclusive by construction, so a dequeued thread
     * is always safe to run and a queued thread is never live on a CPU.
     */
    int on_cpu;
    int on_rq;

    /*
     * v0.8 Phase 7: real CPU accounting — the count of preemption timer ticks this
     * thread was the running thread for. Incremented in exactly one place,
     * timer_preempt_decide_core() (timer_preempt.c), by the CPU that took the tick
     * on the thread it interrupted. NO LOCK, deliberately and safely: that CPU is
     * the thread's owner for the whole window (on_cpu == 1, so per the flags above
     * no other CPU may run or queue it), so this is a single-writer field.
     *
     * Readers (SYS_PROC_STAT) are report-only and take a plain relaxed read: a tick
     * landing mid-snapshot yields a count one off, which is what "sampled while
     * running" honestly means. It is never used for any scheduling or security
     * decision, so there is nothing to make consistent at higher cost.
     *
     * This is the ONLY source of per-thread CPU time in the system. It is a real
     * measurement — if the preemption timer is not running, it stays 0 rather than
     * being estimated from anything.
     */
    uint64_t ticks;

    /*
     * 1 exactly while this thread sleeps in SYS_THREAD_PARK. Written only under
     * syscall.c's proc_lock; it is how SYS_THREAD_UNPARK tells a parked worker
     * apart from a thread blocked in sys_wait or on an IPC channel.
     */
    int parked;

    /*
     * Phase 3 (ADR-0010 revisit): lazy FPU/SSE save area — 512 bytes, the
     * FXSAVE/FXRSTOR format in 64-bit mode (x87 + MXCSR + XMM0..15). See
     * include/fpu.h for the full ownership protocol; the short version is
     * that fpu_on_switch() eagerly saves whichever thread's state is live
     * in this CPU's registers into ITS area before leaving it, and the #NM
     * handler restores the incoming thread's area (or fninit on first use,
     * tracked by fpu_used) before that thread's first FPU instruction
     * resumes. 16-byte alignment is an architectural FXSAVE requirement.
     *
     * fpu_used is 0 until this thread's first #NM: a fresh thread's
     * fpu_area is unvalidated (its PMM page may hold prior contents), so
     * fxrstor must never run against it — fninit + a documented MXCSR
     * reset value is the first-use path instead.
     */
    __attribute__((aligned(16))) uint64_t fpu_area[64];
    int fpu_used;
};

/*
 * Assigns the next unique thread ID, initializes state to THREAD_READY,
 * sets up the initial cpu_context (rsp pointing to the top of the
 * caller-supplied stack, aligned; other fields zeroed — Stage C defines
 * exactly what "ready to be switched into for the first time" requires
 * on the initial stack, since that's a context-switch-mechanism concern,
 * not a data-structure one), and links the thread into owner's thread
 * list. Does NOT touch the scheduler's ready queue — see
 * scheduler_enqueue() for that, kept as an explicit separate step so
 * Stage A's tests can verify thread creation independent of scheduling.
 */
void thread_init(struct thread *t, struct process *owner,
                  void *stack_base, uint64_t stack_size);

/*
 * v0.3 Stage B: PMM-backed variant of thread_init(). Allocates exactly
 * ONE physical page (PMM_PAGE_SIZE, see kernel/mm/pmm.h) via
 * physical_page_alloc() and uses it as the thread's kernel stack, then
 * calls thread_init() with it.
 *
 * Exactly one page, not a multi-page/contiguous allocation — the PMM's
 * physical_page_alloc() has no contiguous-multi-page-allocation
 * guarantee (single 4KiB pages only), and adding one would be new PMM
 * surface not required by v0.3's own minimal scope. One page (4096
 * bytes) is a tight but workable stack for v0.3's simple thread bodies
 * (a loop calling thread_yield() and writing to serial — see the
 * runtime acceptance test). A future milestone that needs larger
 * stacks would need either a real contiguous allocator or a VMM that
 * can map multiple physical pages into one contiguous virtual range —
 * both explicitly out of v0.3's scope.
 *
 * Returns 1 on success, 0 if the PMM is exhausted (physical_page_alloc()
 * returned NULL) — caller must check this; a thread whose creation
 * failed must not be enqueued on the scheduler.
 */
int thread_create(struct thread *t, struct process *owner);

/*
 * v0.3 Stage B: the PMM-aware counterpart to thread_exit(). Ensures the
 * thread is marked TERMINATED (calling thread_exit() itself if that
 * hasn't already happened — safe either way, thread_exit() is
 * documented idempotent), then frees its kernel stack via
 * physical_page_free() and clears stack_base/stack_size so a repeated
 * call is a safe no-op rather than relying solely on the PMM's own
 * double-free protection (ADR-0009) — this keeps this file's own
 * bookkeeping honest about what it currently owns, not just correct by
 * accident because a lower layer happens to also be defensive.
 */
void thread_destroy(struct thread *t);

/*
 * v0.3 Stage C: prepares an already-created thread (via thread_init()
 * or thread_create()) to be switched into for the very first time.
 *
 * Writes `entry`'s address onto the top of the thread's stack and
 * moves context.rsp down to point at it. context_switch() is identical
 * code whether it's resuming a previously-run thread or bootstrapping a
 * brand new one — its final `ret` just pops whatever's on top of the
 * stack rsp points to. For a thread that has run before, that's really
 * a saved return address from an earlier call into context_switch(). A
 * virgin stack has no such thing — so this function manufactures one,
 * making the stack look exactly like a suspended call frame whose
 * "caller" was about to receive control at `entry`. See
 * kernel/arch/x86_64/cpu/context_switch.asm's header comment for the
 * other half of how this works.
 *
 * `entry` takes no arguments and must never return — v0.3 threads call
 * thread_exit()/thread_destroy() and then yield to another thread
 * instead (see the Stage D/G runtime acceptance test for the pattern).
 * Passing an argument to `entry` is deliberately not supported: doing
 * so would need an extra register (rdi) that isn't part of the minimal
 * callee-saved-only cpu_context (context.h), and v0.3's test threads
 * don't need it — each can simply be its own named function.
 *
 * Must be called before this thread is ever handed to context_switch()
 * as the incoming context; calling it on a thread that has already run
 * would silently corrupt its real, live execution state.
 */
void thread_prepare_entry(struct thread *t, void (*entry)(void));

/*
 * Marks a thread TERMINATED and unlinks it from its owner's thread
 * list. Does NOT free stack_base — see thread_destroy() (Stage B) for
 * the PMM-aware function responsible for that. Kept as a distinct,
 * lower-level function so this file's zero-hardware-dependency logic
 * (state machine, list unlinking) stays testable independent of PMM
 * behavior, even though thread_destroy() now composes the two.
 */
void thread_exit(struct thread *t);

/*
 * v0.3 Stage F: the preemptive-mechanism counterpart to
 * thread_prepare_entry(). Builds a SYNTHETIC full-register interrupt
 * frame directly on the thread's own stack — RFLAGS (interrupts
 * enabled: bit 1 always set + bit 9 IF, i.e. 0x202), CS (the real,
 * actual current code segment, read via arch_read_current_cs() —
 * kernel/arch/x86_64/cpu/preempt.h — NEVER a hardcoded value; this
 * used to say "0x08, the same kernel code segment idt.c's set_gate()
 * already uses" — that was a real, confirmed bug: an unverified
 * assumption, independently duplicated in both files, that happened to
 * agree only if 0x08 was actually correct. Both files now call the
 * SAME function instead of each hardcoding their own guess), RIP
 * (`entry`'s address), and all 15 general-purpose registers zeroed
 * (fresh thread, nothing meaningful to preserve yet) — laid out in
 * EXACTLY the same order kernel/arch/x86_64/cpu/timer_isr.asm's push
 * sequence produces, so the very first time this thread is switched
 * into via the preemptive path, its pop+iretq epilogue can't tell the
 * difference between "resuming a thread that was really interrupted"
 * and "resuming this synthetic first-entry frame."
 *
 * This is the direct preemptive analogue of thread_prepare_entry(), and
 * exists for the same structural reason: without it, a thread would
 * need special-case "first ever preemptive switch" handling distinct
 * from "resuming a previously-preempted thread," which is exactly the
 * kind of asymmetry that's easy to get subtly wrong. With it, every
 * thread is preemptively switchable from the moment it's created,
 * uniformly.
 *
 * Sets t->preempt_rsp. Does NOT touch t->context/context.rsp — see
 * thread.h's comment on preempt_rsp for why those stay genuinely
 * separate. `entry` has the same no-argument, never-returns contract as
 * thread_prepare_entry()'s `entry` parameter.
 */
void thread_prepare_preemptive_entry(struct thread *t, void (*entry)(void));

/*
 * v0.6 Address Space Isolation: Prepare a thread to start in user mode.
 * Similar to thread_prepare_preemptive_entry, but sets CS/SS to ring 3
 * and uses the user_entry/user_stack from the thread structure.
 */
void thread_prepare_user_entry(struct thread *t);

#endif /* BUDDY_THREAD_H */
