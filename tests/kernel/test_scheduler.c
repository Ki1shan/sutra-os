/*
 * tests/kernel/test_scheduler.c
 *
 * Real, runnable unit tests for kernel/proc/{process,thread,scheduler}.c
 * — compiled and executed natively on the host, exactly like
 * tests/kernel/test_pmm.c, since all three files deliberately have zero
 * hardware dependency at this stage (v0.3 Stage A: data structures and
 * bookkeeping only — no real context switching, no PMM-backed stacks;
 * see thread.h's file comment for why).
 *
 * No test framework dependency — plain C, printf, exit codes. Build/run:
 *   gcc -Wall -Wextra -Ikernel/include -o /tmp/test_scheduler \
 *       tests/kernel/test_scheduler.c \
 *       kernel/proc/process.c kernel/proc/thread.c kernel/proc/scheduler.c
 *   /tmp/test_scheduler
 */

#include <stdio.h>
#include <stdint.h>
#include <assert.h>
#include <string.h>
#include "../../kernel/proc/process.h"
#include "../../kernel/proc/thread.h"
#include "../../kernel/include/cpu_local.h"
#include "../../kernel/proc/scheduler.h"
#include "../../kernel/include/cpu_local.h"

// Mock serial for host tests
void serial_write(const char *msg) { (void)msg; }
void serial_write_hex64(uint64_t val) { (void)val; }
void serial_write_dec64(uint64_t val) { (void)val; }

// We mock the context switch block to capture what the scheduler *attempted*
// to switch to, without actually swapping CPU registers on the host.

static int tests_run = 0;
static int tests_failed = 0;

#define CHECK(cond, msg) do { \
    tests_run++; \
    if (!(cond)) { \
        tests_failed++; \
        printf("FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); \
    } else { \
        printf("PASS: %s\n", msg); \
    } \
} while (0)

/* Host-side stand-in stacks — real PMM-backed stacks are Stage B's
 * concern, not Stage A's. A plain static byte array is all a bookkeeping
 * test needs: thread_init() only reads stack_base/stack_size to compute
 * an initial rsp value, it never writes through the pointer at this
 * stage. */
static uint8_t stack_a[4096];
static uint8_t stack_b[4096];
static uint8_t stack_c[4096];

static void test_process_basic(void)
{
    printf("\n-- process: basic init --\n");

    struct process p;
    process_init(&p, "test-process");

    CHECK(p.id != 0, "process gets a non-zero id (0 is the reserved sentinel)");
    CHECK(p.thread_count == 0, "freshly initialized process owns zero threads");
    CHECK(p.threads == NULL, "freshly initialized process's thread list is empty");
}

static void test_process_unique_ids(void)
{
    printf("\n-- process: unique ids across instances --\n");

    struct process p1, p2, p3;
    process_init(&p1, "p1");
    process_init(&p2, "p2");
    process_init(&p3, "p3");

    CHECK(p1.id != p2.id && p2.id != p3.id && p1.id != p3.id,
          "three processes created in sequence all get distinct ids");
}

static void test_thread_basic(void)
{
    printf("\n-- thread: basic init and ownership --\n");

    struct process p;
    process_init(&p, "owner");

    struct thread t;
    thread_init(&t, &p, stack_a, sizeof(stack_a));

    CHECK(t.id != 0, "thread gets a non-zero id (0 is the reserved sentinel)");
    CHECK(t.state == THREAD_READY, "a freshly created thread starts THREAD_READY");
    CHECK(t.owner == &p, "thread's owner pointer is set correctly");
    CHECK(p.thread_count == 1, "owning process's thread_count reflects the new thread");
    CHECK(p.threads == &t, "owning process's thread list head is the new thread");
}

static void test_thread_unique_ids(void)
{
    printf("\n-- thread: unique ids across instances --\n");

    struct process p;
    process_init(&p, "owner");

    struct thread t1, t2, t3;
    thread_init(&t1, &p, stack_a, sizeof(stack_a));
    thread_init(&t2, &p, stack_b, sizeof(stack_b));
    thread_init(&t3, &p, stack_c, sizeof(stack_c));

    CHECK(t1.id != t2.id && t2.id != t3.id && t1.id != t3.id,
          "three threads created in sequence all get distinct ids");
    CHECK(p.thread_count == 3, "owning process's thread_count reflects all three threads");
}

static void test_thread_stack_rsp_alignment(void)
{
    printf("\n-- thread: initial rsp is 16-byte aligned --\n");

    struct process p;
    process_init(&p, "owner");

    struct thread t;
    thread_init(&t, &p, stack_a, sizeof(stack_a));

    CHECK(t.context.rsp % 16 == 0, "initial context.rsp is 16-byte aligned per the System V ABI");
    CHECK(t.context.rsp <= (uint64_t)(uintptr_t)stack_a + sizeof(stack_a),
          "initial context.rsp does not point past the top of the provided stack");
    CHECK(t.context.rsp > (uint64_t)(uintptr_t)stack_a,
          "initial context.rsp is within the provided stack region, not before it");
}

static void test_thread_exit_unlinks(void)
{
    printf("\n-- thread: exit marks TERMINATED and unlinks from owner --\n");

    struct process p;
    process_init(&p, "owner");

    struct thread t1, t2;
    thread_init(&t1, &p, stack_a, sizeof(stack_a));
    thread_init(&t2, &p, stack_b, sizeof(stack_b));
    CHECK(p.thread_count == 2, "both threads registered with owner before exit");

    thread_exit(&t1);

    CHECK(t1.state == THREAD_TERMINATED, "exited thread's state becomes THREAD_TERMINATED");
    CHECK(p.thread_count == 1, "owner's thread_count decrements after exit");
    CHECK(p.threads == &t2, "owner's thread list still contains the exited thread (zombie), head is t2");
}

static void test_thread_exit_is_safe_if_not_in_list(void)
{
    printf("\n-- thread: exit is a safe no-op if already removed --\n");
    printf("   (mirrors the PMM's 'ignore invalid input, do not corrupt state' philosophy)\n");

    struct process p;
    process_init(&p, "owner");

    struct thread t;
    thread_init(&t, &p, stack_a, sizeof(stack_a));
    thread_exit(&t);   /* first exit: removes it normally */
    CHECK(p.thread_count == 0, "thread_count correctly reaches zero after the one thread exits");

    thread_exit(&t);   /* second exit on the same thread: must not corrupt state */
    CHECK(p.thread_count == 0, "a second exit on an already-exited thread does not underflow thread_count");
    CHECK(t.state == THREAD_TERMINATED, "state remains THREAD_TERMINATED, unchanged by the redundant call");
}

static void test_scheduler_basic_round_robin(void)
{
    printf("\n-- scheduler: basic round-robin over 3 threads --\n");

    struct process p;
    process_init(&p, "owner");

    struct thread t1, t2, t3;
    thread_init(&t1, &p, stack_a, sizeof(stack_a));
    thread_init(&t2, &p, stack_b, sizeof(stack_b));
    thread_init(&t3, &p, stack_c, sizeof(stack_c));

    struct scheduler s;
    scheduler_init(&s);
    scheduler_enqueue(&s, &t1);
    scheduler_enqueue(&s, &t2);
    scheduler_enqueue(&s, &t3);

    struct thread *n1 = scheduler_pick_next(&s);
    CHECK(n1 == &t1, "first pick returns the first-enqueued thread (FIFO)");
    CHECK(n1->state == THREAD_RUNNING, "picked thread's state becomes THREAD_RUNNING");
    CHECK(get_cpu_local()->current == &t1, "scheduler's current pointer reflects the picked thread");

    /* Simulates what Stage D's yield() will do: a thread that yields
     * voluntarily (as opposed to blocking or exiting) transitions
     * itself back to THREAD_READY BEFORE the next scheduling decision
     * is made. scheduler_pick_next() deliberately does not do this
     * itself — it can't distinguish "voluntarily continuing" from
     * "blocked" or "terminated" without being told, and getting that
     * wrong (e.g. auto-reviving a blocked or exited thread) would be a
     * real correctness bug, not a convenience. */
    t1.state = THREAD_READY;

    struct thread *n2 = scheduler_pick_next(&s);
    CHECK(n2 == &t2, "second pick returns the second-enqueued thread");
    CHECK(n1->state == THREAD_READY, "the previously-running thread returns to THREAD_READY (re-enqueued, not lost)");

    t2.state = THREAD_READY;
    struct thread *n3 = scheduler_pick_next(&s);
    CHECK(n3 == &t3, "third pick returns the third-enqueued thread");

    t3.state = THREAD_READY;
    struct thread *n4 = scheduler_pick_next(&s);
    CHECK(n4 == &t1, "fourth pick wraps back around to the first thread (genuine round-robin, not FIFO-then-stop)");

    t1.state = THREAD_READY;
    struct thread *n5 = scheduler_pick_next(&s);
    CHECK(n5 == &t2, "fifth pick continues the cycle correctly (2nd time around)");
}

static void test_scheduler_empty_queue(void)
{
    printf("\n-- scheduler: empty ready queue returns NULL, not garbage --\n");

    struct scheduler s;
    scheduler_init(&s);

    struct thread *n = scheduler_pick_next(&s);
    CHECK(n == NULL, "picking from an empty scheduler returns NULL deterministically");
    CHECK(get_cpu_local()->current == NULL, "scheduler's current pointer remains NULL when nothing is runnable");
}

static void test_scheduler_terminated_thread_not_requeued(void)
{
    printf("\n-- scheduler: a thread that exited is not re-enqueued --\n");
    printf("   (distinguishes voluntary yield [state stays THREAD_READY] from\n");
    printf("    termination [state becomes THREAD_TERMINATED] — only the former\n");
    printf("    causes scheduler_pick_next to re-enqueue the outgoing thread)\n");

    struct process p;
    process_init(&p, "owner");

    struct thread t1, t2;
    thread_init(&t1, &p, stack_a, sizeof(stack_a));
    thread_init(&t2, &p, stack_b, sizeof(stack_b));

    struct scheduler s;
    scheduler_init(&s);
    scheduler_enqueue(&s, &t1);
    scheduler_enqueue(&s, &t2);

    struct thread *n1 = scheduler_pick_next(&s);
    CHECK(n1 == &t1, "first pick is t1, as expected");

    /* t1 terminates instead of yielding: */
    thread_exit(&t1);

    struct thread *n2 = scheduler_pick_next(&s);
    CHECK(n2 == &t2, "second pick is t2");

    /* t2 yields voluntarily (simulating Stage D's future yield()) — see
     * the comment in test_scheduler_basic_round_robin for why this step
     * is necessary and not scheduler_pick_next()'s job to do implicitly. */
    t2.state = THREAD_READY;

    struct thread *n3 = scheduler_pick_next(&s);
    CHECK(n3 == &t2, "third pick is STILL t2 — t1 was terminated, not re-enqueued, so t2 is the only runnable thread and round-robins with itself");
    CHECK(t1.state == THREAD_TERMINATED, "t1's state remained THREAD_TERMINATED throughout, never reset by the scheduler");
}

int main(void)
{
    test_process_basic();
    test_process_unique_ids();
    test_thread_basic();
    test_thread_unique_ids();
    test_thread_stack_rsp_alignment();
    test_thread_exit_unlinks();
    test_thread_exit_is_safe_if_not_in_list();
    test_scheduler_basic_round_robin();
    test_scheduler_empty_queue();
    test_scheduler_terminated_thread_not_requeued();

    printf("\n=== %d/%d tests passed ===\n", tests_run - tests_failed, tests_run);
    return tests_failed == 0 ? 0 : 1;
}
