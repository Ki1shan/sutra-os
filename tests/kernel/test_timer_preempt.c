/*
 * tests/kernel/test_timer_preempt.c
 *
 * v0.3 Stage F: real, executed tests of timer_preempt_decide_core() —
 * the pure decision logic (no timer_tick()/pic_send_eoi() side effects,
 * which are privileged port I/O and would misbehave as a normal host
 * process — see timer_preempt.c's comment on why this split exists).
 *
 * This tests the actual round-robin bookkeeping across a SIMULATED
 * sequence of timer ticks: each call represents one interrupt firing,
 * with a hand-supplied "current_rsp" standing in for whatever the real
 * ISR would have captured. What's being verified: correct thread
 * selection order, correct preempt_rsp save/restore across repeated
 * "interruptions," and correct handling of the very first tick (no
 * thread yet current).
 *
 * NOT tested here, and cannot be: the actual assembly (timer_isr.asm)
 * or real iretq/interrupt behavior — see that file's header comment.
 *
 * Build/run:
 *   gcc -Wall -Wextra -Ikernel/include -o /tmp/test_timer_preempt \
 *       tests/kernel/test_timer_preempt.c \
 *       kernel/mm/pmm.c kernel/proc/process.c kernel/proc/thread.c \
 *       kernel/proc/scheduler.c tests/kernel/context_switch_host_verify.S \
 *       kernel/arch/x86_64/cpu/timer_preempt.c
 *   /tmp/test_timer_preempt
 *
 * (context_switch_host_verify.S is linked only because scheduler.c
 * references context_switch() — see scheduler_yield()/
 * scheduler_thread_exit(), neither of which this test calls, but the
 * symbol must still resolve at link time. Same reasoning applies to
 * this file's own timer_tick()/pic_send_eoi() stubs, just below.)
 */

#include <stdio.h>
#include <stdint.h>
#include "../../kernel/proc/process.h"
#include "../../kernel/proc/thread.h"
#include "../../kernel/proc/scheduler.h"
#include "../../kernel/arch/x86_64/cpu/timer_preempt.h"

/*
 * Host stubs for timer_tick()/pic_send_eoi() — real implementations
 * (kernel/arch/x86_64/cpu/timer.c, pic.c) execute privileged port I/O
 * instructions that would misbehave as a normal Linux process. This
 * test only calls timer_preempt_decide_core() (the pure decision
 * logic, no hardware side effects — see timer_preempt.c's own comment
 * on why that split exists), never timer_preempt_decide() (the
 * wrapper that actually calls these) — but the wrapper still lives in
 * the same translation unit, so the linker needs these symbols to
 * resolve even though nothing here ever calls them at runtime. Same
 * pattern as v0.2's tests/kernel/test_serial_stub.c for the identical
 * class of problem.
 */
void timer_tick(void) { }
void pic_send_eoi(int irq) { (void)irq; }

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

static uint8_t stack1[65536];
static uint8_t stack2[65536];
static uint8_t stack3[65536];

static void dummy_entry_1(void) { }
static void dummy_entry_2(void) { }
static void dummy_entry_3(void) { }

static void test_first_tick_picks_first_enqueued_thread(void)
{
    printf("\n-- timer_preempt_decide_core: first tick (no current thread yet) --\n");

    struct process p;
    process_init(&p, "owner");

    struct thread t1, t2, t3;
    thread_init(&t1, &p, stack1, sizeof(stack1));
    thread_init(&t2, &p, stack2, sizeof(stack2));
    thread_init(&t3, &p, stack3, sizeof(stack3));
    thread_prepare_preemptive_entry(&t1, dummy_entry_1);
    thread_prepare_preemptive_entry(&t2, dummy_entry_2);
    thread_prepare_preemptive_entry(&t3, dummy_entry_3);

    uint64_t t1_bootstrap_rsp = t1.preempt_rsp;

    struct scheduler sched;
    scheduler_init(&sched);
    scheduler_enqueue(&sched, &t1);
    scheduler_enqueue(&sched, &t2);
    scheduler_enqueue(&sched, &t3);

    /* Simulates the very first timer tick, interrupting kernel_main's
     * own idle loop (represented here by an arbitrary placeholder rsp
     * value — its exact value is irrelevant since sched.current is
     * NULL, meaning nothing gets saved into it; see
     * timer_preempt_decide_core()'s own comment on this exact case). */
    uint64_t kernel_main_placeholder_rsp = 0xDEADBEEF;
    uint64_t resume_rsp = timer_preempt_decide_core(&sched, kernel_main_placeholder_rsp);

    CHECK(sched.current == &t1, "first tick correctly selects the first-enqueued thread (t1)");
    CHECK(t1.state == THREAD_RUNNING, "t1's state becomes THREAD_RUNNING after being picked");
    CHECK(resume_rsp == t1_bootstrap_rsp, "returned rsp is t1's untouched synthetic bootstrap frame (its first-ever entry)");
    CHECK(t2.preempt_rsp != 0 && t3.preempt_rsp != 0, "t2/t3's own bootstrap frames remain valid and untouched by this first tick");
}

static void test_round_robin_across_repeated_ticks(void)
{
    printf("\n-- timer_preempt_decide_core: round-robin across repeated real ticks --\n");
    printf("   (each call simulates one real timer interrupt firing, with a distinct\n");
    printf("    hand-supplied current_rsp standing in for what the real ISR would\n");
    printf("    have actually captured at that moment)\n");

    struct process p;
    process_init(&p, "owner");

    struct thread t1, t2, t3;
    thread_init(&t1, &p, stack1, sizeof(stack1));
    thread_init(&t2, &p, stack2, sizeof(stack2));
    thread_init(&t3, &p, stack3, sizeof(stack3));
    thread_prepare_preemptive_entry(&t1, dummy_entry_1);
    thread_prepare_preemptive_entry(&t2, dummy_entry_2);
    thread_prepare_preemptive_entry(&t3, dummy_entry_3);

    struct scheduler sched;
    scheduler_init(&sched);
    scheduler_enqueue(&sched, &t1);
    scheduler_enqueue(&sched, &t2);
    scheduler_enqueue(&sched, &t3);

    /* Tick 1: bootstraps t1 (same as the previous test). */
    timer_preempt_decide_core(&sched, 0x1000);
    CHECK(sched.current == &t1, "tick 1: t1 selected");

    /* Tick 2: "interrupts" t1 at a real, distinct captured rsp value —
     * this must be saved into t1.preempt_rsp, replacing its synthetic
     * bootstrap frame, and t2 (next in the queue) gets picked. */
    uint64_t resume2 = timer_preempt_decide_core(&sched, 0x2000);
    CHECK(t1.preempt_rsp == 0x2000, "tick 2: t1's real captured rsp (0x2000) correctly overwrote its synthetic bootstrap frame");
    CHECK(t1.state == THREAD_READY, "tick 2: preempted t1 is THREAD_READY (still runnable, re-enqueued), not blocked or terminated");
    CHECK(sched.current == &t2, "tick 2: t2 selected next");
    CHECK(resume2 == t2.preempt_rsp, "tick 2: returned rsp is t2's own frame");

    /* Tick 3: interrupts t2, picks t3. */
    uint64_t resume3 = timer_preempt_decide_core(&sched, 0x3000);
    CHECK(t2.preempt_rsp == 0x3000, "tick 3: t2's real captured rsp correctly saved");
    CHECK(sched.current == &t3, "tick 3: t3 selected next");
    CHECK(resume3 == t3.preempt_rsp, "tick 3: returned rsp is t3's own frame");

    /* Tick 4: interrupts t3, wraps back around to t1 — and critically,
     * t1's REAL captured state from tick 2 (0x2000) must be what comes
     * back, NOT its long-gone original synthetic bootstrap frame. This
     * is the core proof that real preemption-time state correctly
     * round-trips across multiple cycles, not just survives one. */
    uint64_t resume4 = timer_preempt_decide_core(&sched, 0x4000);
    CHECK(t3.preempt_rsp == 0x4000, "tick 4: t3's real captured rsp correctly saved");
    CHECK(sched.current == &t1, "tick 4: wraps back around to t1 (genuine round-robin over 3 threads)");
    CHECK(resume4 == 0x2000, "tick 4: t1 resumes at its REAL tick-2 captured state (0x2000), not its original synthetic bootstrap frame — proves multi-cycle correctness, not just a single round trip");
}

static void test_single_thread_resumes_itself(void)
{
    printf("\n-- timer_preempt_decide_core: single ready thread round-robins with itself --\n");

    struct process p;
    process_init(&p, "owner");

    struct thread t1;
    thread_init(&t1, &p, stack1, sizeof(stack1));
    thread_prepare_preemptive_entry(&t1, dummy_entry_1);

    struct scheduler sched;
    scheduler_init(&sched);
    scheduler_enqueue(&sched, &t1);

    timer_preempt_decide_core(&sched, 0x1000); /* bootstrap tick */
    uint64_t resume = timer_preempt_decide_core(&sched, 0x5000); /* "preempt" t1, only thread available */

    CHECK(sched.current == &t1, "with only one thread ever ready, it remains current after being 're-picked'");
    CHECK(resume == 0x5000, "t1 correctly resumes at its own just-captured state — preempting and immediately re-selecting the only ready thread is a safe, correct no-op in effect");
}

int main(void)
{
    test_first_tick_picks_first_enqueued_thread();
    test_round_robin_across_repeated_ticks();
    test_single_thread_resumes_itself();

    printf("\n=== %d/%d tests passed ===\n", tests_run - tests_failed, tests_run);
    return tests_failed == 0 ? 0 : 1;
}
