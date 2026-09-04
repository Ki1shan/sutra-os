/*
 * tests/kernel/test_scheduler_integration.c
 *
 * v0.3 Stage D: the REAL production code — kernel/proc/scheduler.c's
 * scheduler_yield()/scheduler_pick_next(), kernel/proc/thread.c's
 * thread_init()/thread_prepare_entry()/thread_exit() — driving 3 real
 * threads through genuine round-robin scheduling with genuine context
 * switches, linked against the host context_switch twin
 * (context_switch_host_verify.S). This is materially stronger evidence
 * than test_context_switch_host.c's fixed 2-thread ping-pong: that file
 * proved the raw ABI mechanism works; this file proves the actual
 * scheduler algorithm, thread lifecycle, and context switch all compose
 * correctly together, end to end — using the exact code that will ship.
 *
 * Real, host-backed stacks (thread_init(), not thread_create()) — same
 * reasoning as test_context_switch_host.c and the lesson learned the
 * hard way in test_thread_pmm.c: thread bodies here actually execute,
 * with real function calls and real local state, so their stacks must
 * be real, dereferenceable host memory, not PMM-style placeholder
 * addresses.
 *
 * Build/run:
 *   gcc -Wall -Wextra -Ikernel/include -o /tmp/test_scheduler_integration \
 *       tests/kernel/test_scheduler_integration.c \
 *       tests/kernel/context_switch_host_verify.S \
 *       kernel/proc/process.c kernel/proc/thread.c kernel/proc/scheduler.c \
 *       kernel/mm/pmm.c
 *   /tmp/test_scheduler_integration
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
#include "../../kernel/mm/pmm.h"
#include "../../kernel/arch/x86_64/cpu/context.h"

// Mock serial for host tests
void serial_write(const char *msg) { (void)msg; }
void serial_write_hex64(uint64_t val) { (void)val; }
void serial_write_dec64(uint64_t val) { (void)val; }

#define ITERATIONS 3

static struct process proc;
static struct scheduler sched;

static struct thread t1, t2, t3;
static uint8_t stack1[65536];
static uint8_t stack2[65536];
static uint8_t stack3[65536];

static struct cpu_context ctx_main;

static char trace[64];
static int trace_len = 0;

static void trace_append(char c)
{
    trace[trace_len++] = c;
    trace[trace_len] = '\0';
}

/*
 * Shared body logic. Each thread's actual entry function (below) is
 * distinct and takes no arguments — thread_prepare_entry() deliberately
 * doesn't support passing one (see its own comment) — so each wrapper
 * just hardcodes which thread/id it represents.
 */
static void thread_body_common(char id, struct thread *self)
{
    for (int i = 0; i < ITERATIONS; i++) {
        trace_append(id);
        scheduler_yield(&sched);
    }

    scheduler_thread_exit(&sched);

    /* Only reached if this was the last thread standing — see
     * scheduler_thread_exit()'s own comment for why it can't do this
     * hand-off itself (it has no notion of "main," only of scheduler-
     * registered threads). */
    context_switch(&self->context, &ctx_main);

    /* Truly unreachable: ctx_main is never re-entered a second time
     * pointing back here. If execution ever gets here, something is
     * badly wrong. */
    for (;;) { }
}

static void body_1(void) { thread_body_common('1', &t1); }
static void body_2(void) { thread_body_common('2', &t2); }
static void body_3(void) { thread_body_common('3', &t3); }

int main(void)
{
    int tests_run = 0;
    int tests_failed = 0;

    printf("-- scheduler integration: 3 real threads, real round-robin, real context switching --\n");

    process_init(&proc, "test-process");
    scheduler_init(&sched);

    thread_init(&t1, &proc, stack1, sizeof(stack1));
    thread_init(&t2, &proc, stack2, sizeof(stack2));
    thread_init(&t3, &proc, stack3, sizeof(stack3));

    thread_prepare_entry(&t1, body_1);
    thread_prepare_entry(&t2, body_2);
    thread_prepare_entry(&t3, body_3);

    scheduler_enqueue(&sched, &t1);
    scheduler_enqueue(&sched, &t2);
    scheduler_enqueue(&sched, &t3);

    struct thread *first = scheduler_pick_next(&sched);
    context_switch(&ctx_main, &first->context);

    /* Resumes here once all three threads have finished and the last
     * one explicitly switched back — proving the FULL round trip, all
     * 3 threads, all real scheduling decisions, not a partial run. */
    trace_append('M');

    printf("Observed trace: \"%s\"\n", trace);

    tests_run++;
    if (strcmp(trace, "123123123M") == 0) {
        printf("PASS: trace exactly matches \"123123123M\" — genuine round-robin across 3 real threads (3 iterations each, interleaved, not run sequentially), all threads' lifecycles completed (THREAD_TERMINATED, unlinked from owner), and control correctly returned to main afterward\n");
    } else {
        tests_failed++;
        printf("FAIL: expected \"123123123M\", got \"%s\"\n", trace);
    }

    tests_run++;
    if (proc.thread_count == 0) {
        printf("PASS: all 3 threads correctly unlinked from their owning process after exiting (thread_count back to 0)\n");
    } else {
        tests_failed++;
        printf("FAIL: process.thread_count is %llu, expected 0 — a thread's exit did not correctly unlink it\n", (unsigned long long)proc.thread_count);
    }

    tests_run++;
    if (t1.state == THREAD_TERMINATED && t2.state == THREAD_TERMINATED && t3.state == THREAD_TERMINATED) {
        printf("PASS: all 3 threads' final state is THREAD_TERMINATED\n");
    } else {
        tests_failed++;
        printf("FAIL: not all threads reached THREAD_TERMINATED (t1=%d t2=%d t3=%d)\n", t1.state, t2.state, t3.state);
    }

    printf("\n=== %d/%d tests passed ===\n", tests_run - tests_failed, tests_run);
    return tests_failed == 0 ? 0 : 1;
}
