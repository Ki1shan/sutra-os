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
#include <assert.h>
#include <string.h>

#include "../../kernel/proc/process.h"
#include "../../kernel/proc/thread.h"
#include "../../kernel/include/cpu_local.h"
#include "../../kernel/proc/scheduler.h"
#include "../../kernel/include/cpu_local.h"
#include "../../kernel/mm/pmm.h"
#include "../../kernel/arch/x86_64/cpu/context.h"
#include "../../kernel/arch/x86_64/cpu/preempt.h"
#include "../../kernel/arch/x86_64/cpu/timer_preempt.h"

// Mock serial for host tests
void serial_write(const char *msg) { (void)msg; }
void serial_write_hex64(uint64_t val) { (void)val; }
void serial_write_dec64(uint64_t val) { (void)val; }

/*
 * The serial.h atomic-line bracket, stubbed. timer_preempt.c's
 * report_scheduling_live() emits its one-shot-per-CPU "[smp] cpu scheduling
 * LIVE" marker through this bracket rather than a run of serial_write() calls,
 * because on real hardware that marker is emitted from inside the timer ISR on
 * every CPU and three unlocked-between writes let another core splice itself
 * into the middle of the line. Nothing about that matters on the host — these
 * exist only so the link resolves; the real ones are in kernel/drivers/serial.c,
 * which no host test links (it is port I/O top to bottom).
 */
uint64_t serial_line_begin(void) { return 0; }
void serial_line_str(const char *msg) { (void)msg; }
void serial_line_dec64(uint64_t val) { (void)val; }
void serial_line_hex64(uint64_t val) { (void)val; }
void serial_line_end(uint64_t flags) { (void)flags; }

/*
 * Host stubs for timer_tick()/lapic_eoi() — real implementations
 * (kernel/arch/x86_64/cpu/timer.c, lapic.c) execute privileged port I/O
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
void lapic_eoi(void) { }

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

/*
 * v0.8 SMP: one simulated timer interrupt, END TO END.
 *
 * A real tick is TWO calls, not one, and the split is the whole point of the SMP
 * switch protocol: timer_isr.asm calls timer_preempt_decide_core() to choose the
 * next thread, does `mov rsp, rax` to land on that thread's frame, and only THEN
 * calls sched_post_switch() -> scheduler_finish_switch(), which is what clears the
 * outgoing thread's on_cpu and returns it to the shared ready queue.
 *
 * Before v0.8 the re-enqueue happened inside the decide function, so a one-call
 * tick was a faithful simulation. It no longer is: publishing the outgoing thread
 * while this CPU is still standing on its kernel stack is exactly the bug the
 * split exists to prevent (another CPU would iretq onto a stack still in use).
 * Every tick in this file therefore goes through this helper, which mirrors the
 * assembly's real order — strictly better coverage than before, since it now
 * exercises scheduler_finish_switch() too.
 */
static uint64_t simulated_tick(struct scheduler *s, uint64_t captured_rsp)
{
    uint64_t next_rsp = timer_preempt_decide_core(s, captured_rsp);
    sched_post_switch(); /* == the ISR, after `mov rsp, rax` */
    return next_rsp;
}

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
    timer_preempt_init(&sched);   /* binds g_sched, which sched_post_switch() needs */
    scheduler_enqueue(&sched, &t1);
    scheduler_enqueue(&sched, &t2);
    scheduler_enqueue(&sched, &t3);

    /* Simulates the very first timer tick, interrupting kernel_main's
     * own idle loop (represented here by an arbitrary placeholder rsp
     * value — its exact value is irrelevant since get_cpu_local()->current is
     * NULL, meaning nothing gets saved into it; see
     * timer_preempt_decide_core()'s own comment on this exact case). */
    uint64_t kernel_main_placeholder_rsp = 0xDEADBEEF;
    uint64_t resume_rsp = simulated_tick(&sched, kernel_main_placeholder_rsp);

    CHECK(get_cpu_local()->current == &t1, "first tick correctly selects the first-enqueued thread (t1)");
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
    timer_preempt_init(&sched);
    scheduler_enqueue(&sched, &t1);
    scheduler_enqueue(&sched, &t2);
    scheduler_enqueue(&sched, &t3);

    /* Tick 1: bootstraps t1 (same as the previous test). */
    simulated_tick(&sched, 0x1000);
    CHECK(get_cpu_local()->current == &t1, "tick 1: t1 selected");

    /* Tick 2: "interrupts" t1 at a real, distinct captured rsp value —
     * this must be saved into t1.preempt_rsp, replacing its synthetic
     * bootstrap frame, and t2 (next in the queue) gets picked. */
    uint64_t resume2 = simulated_tick(&sched, 0x2000);
    CHECK(t1.preempt_rsp == 0x2000, "tick 2: t1's real captured rsp (0x2000) correctly overwrote its synthetic bootstrap frame");
    CHECK(t1.state == THREAD_READY, "tick 2: preempted t1 is THREAD_READY (still runnable, re-enqueued), not blocked or terminated");
    CHECK(t1.on_cpu == 0, "tick 2: sched_post_switch() cleared the outgoing t1's on_cpu — it is now safe for another CPU to resume");
    CHECK(t1.on_rq == 1, "tick 2: and only THEN was t1 published back onto the shared ready queue");
    CHECK(get_cpu_local()->current == &t2, "tick 2: t2 selected next");
    CHECK(t2.on_cpu == 1, "tick 2: the incoming t2 is marked on_cpu, so no other CPU can pick it concurrently");
    CHECK(resume2 == t2.preempt_rsp, "tick 2: returned rsp is t2's own frame");

    /* Tick 3: interrupts t2, picks t3. */
    uint64_t resume3 = simulated_tick(&sched, 0x3000);
    CHECK(t2.preempt_rsp == 0x3000, "tick 3: t2's real captured rsp correctly saved");
    CHECK(get_cpu_local()->current == &t3, "tick 3: t3 selected next");
    CHECK(resume3 == t3.preempt_rsp, "tick 3: returned rsp is t3's own frame");

    /* Tick 4: interrupts t3, wraps back around to t1 — and critically,
     * t1's REAL captured state from tick 2 (0x2000) must be what comes
     * back, NOT its long-gone original synthetic bootstrap frame. This
     * is the core proof that real preemption-time state correctly
     * round-trips across multiple cycles, not just survives one. */
    uint64_t resume4 = simulated_tick(&sched, 0x4000);
    CHECK(t3.preempt_rsp == 0x4000, "tick 4: t3's real captured rsp correctly saved");
    CHECK(get_cpu_local()->current == &t1, "tick 4: wraps back around to t1 (genuine round-robin over 3 threads)");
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
    timer_preempt_init(&sched);
    scheduler_enqueue(&sched, &t1);

    simulated_tick(&sched, 0x1000); /* bootstrap tick */
    uint64_t resume = simulated_tick(&sched, 0x5000); /* "preempt" t1, only thread available */

    CHECK(get_cpu_local()->current == &t1, "with only one thread ever ready, it remains current after being 're-picked'");
    CHECK(resume == 0x5000, "t1 correctly resumes at its own just-captured state — preempting and immediately re-selecting the only ready thread is a safe, correct no-op in effect");
    CHECK(t1.state == THREAD_RUNNING, "the RUNNING -> READY demotion was undone: ->current is RUNNING, matching thread.h's invariant");
    CHECK(t1.on_cpu == 1 && t1.on_rq == 0, "a resume-in-place must NOT publish the thread: still on_cpu, still off the shared queue, so no second CPU can iretq onto the stack this CPU is standing on");
}

int main(void)
{
    test_first_tick_picks_first_enqueued_thread();
    test_round_robin_across_repeated_ticks();
    test_single_thread_resumes_itself();

    printf("\n=== %d/%d tests passed ===\n", tests_run - tests_failed, tests_run);
    return tests_failed == 0 ? 0 : 1;
}
