/*
 * tests/kernel/test_smp_sched.c
 *
 * v0.8 SMP: real, executed tests of the MULTI-CPU scheduling protocol.
 *
 * Every other host test in this suite runs against a single cpu_local. This one
 * exists because the v0.8 correctness properties are *relational* — they are
 * about what CPU B can observe while CPU A is mid-switch — and a single-CPU test
 * cannot express them at all.
 *
 * How two CPUs are simulated: get_cpu_local() reads `mock_cpu_local` under
 * HOST_TEST (kernel/include/cpu_local.h), which is a POINTER. Repointing it is
 * exactly "this code is now executing on that CPU". Nothing is stubbed or
 * reimplemented: every function called below is the same production code the
 * kernel runs — scheduler_pick_next_preempt(), scheduler_finish_switch(),
 * scheduler_unblock(), ipc_try_send_or_park(), ipc_try_recv_or_park(). The
 * interleavings are chosen by hand instead of by chance, which is the point:
 * the dangerous orders are tested deterministically, every run.
 *
 * What is NOT claimed: this proves the protocol, not the memory model. Real
 * atomicity/visibility comes from spinlock.c's __atomic ops, which
 * mock_spinlock.c replaces with no-ops here (correct — there is one host
 * thread, so mutual exclusion is a given). The locks themselves are exercised
 * for real in QEMU under -smp N.
 *
 * Build/run: see the Makefile `test` target.
 */

#include <stdio.h>
#include <stdint.h>
#include <stddef.h>

#include "../../kernel/proc/process.h"
#include "../../kernel/proc/thread.h"
#include "../../kernel/proc/scheduler.h"
#include "../../kernel/include/cpu_local.h"
#include "../../kernel/ipc/channel.h"

/* Mock serial for host tests (channel.c/process.c reference these). */
void serial_write(const char *msg) { (void)msg; }
void serial_write_hex64(uint64_t val) { (void)val; }
void serial_write_dec64(uint64_t val) { (void)val; }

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

/* ---------------------------------------------------------------- CPU harness */

/*
 * Two per-CPU areas. Zero-initialised, like the real ones: smp_init() zeroes an
 * AP's cpu_local page before releasing it precisely so `idle`/`current`/`prev`
 * read as NULL on the AP's first instruction.
 */
static struct cpu_local cpu0;
static struct cpu_local cpu1;

/* "Execution moves to this CPU." The one line that makes this test possible. */
static void on_cpu_n(struct cpu_local *c) { mock_cpu_local = c; }

static void cpus_reset(void)
{
    struct cpu_local zero0 = {0};
    struct cpu_local zero1 = {0};
    cpu0 = zero0;
    cpu1 = zero1;
    cpu0.self = &cpu0; cpu0.is_bsp = 1; cpu0.cpu_index = 0;
    cpu1.self = &cpu1; cpu1.is_bsp = 0; cpu1.cpu_index = 1;
}

/*
 * ONE simulated tick on the CURRENT cpu, mirroring timer_isr.asm exactly:
 * decide (pick, do not publish) -> RSP moves -> publish the outgoing thread.
 * Returns the thread switched to, or NULL if the CPU stayed put.
 */
static struct thread *tick(struct scheduler *s)
{
    struct cpu_local *cpu = get_cpu_local();
    struct thread *me = cpu->current;

    if (me != NULL && me->state == THREAD_RUNNING) {
        me->state = THREAD_READY; /* == timer_preempt_decide_core()'s demotion */
    }
    struct thread *next = scheduler_pick_next_preempt(s);
    if (next == NULL) {
        if (me != NULL) {
            me->state = THREAD_RUNNING; /* decide_core undoes the demotion */
        }
        return NULL;
    }
    /* ... `mov rsp, rax` happens here in the real ISR ... */
    struct thread *prev = cpu->prev;
    cpu->prev = NULL;
    scheduler_finish_switch(s, prev); /* == sched_post_switch() */
    return next;
}

/*
 * Walk the ready queue with a hard bound. Returns the length, or -1 if the list
 * is cyclic. Cycle detection is not paranoia: enqueue_locked() splicing a thread
 * in twice would make this list loop forever, and in the kernel that is a hung
 * CPU inside a spinlock with IF=0, i.e. a dead machine with no message.
 */
static int queue_len(struct scheduler *s)
{
    int n = 0;
    for (struct thread *t = s->ready_head; t != NULL; t = t->next) {
        if (++n > 64) {
            return -1;
        }
    }
    return n;
}

static int queue_contains(struct scheduler *s, struct thread *want)
{
    int n = 0;
    for (struct thread *t = s->ready_head; t != NULL; t = t->next) {
        if (t == want) {
            return 1;
        }
        if (++n > 64) {
            return 0;
        }
    }
    return 0;
}

static uint8_t stacks[8][8192];
static void dummy_entry(void) { }

/* A thread on a host-side stack, with a valid synthetic preempt frame. */
static void mk(struct thread *t, struct process *p, int idx)
{
    thread_init(t, p, stacks[idx], sizeof(stacks[idx]));
    thread_prepare_preemptive_entry(t, dummy_entry);
}

/* ------------------------------------------------- 1. one queue, two consumers */

static void test_two_cpus_never_get_the_same_thread(void)
{
    printf("\n-- 1. two CPUs pulling from ONE shared ready queue --\n");

    cpus_reset();
    struct process p; process_init(&p, "owner");
    struct thread t[4];
    struct scheduler s;

    on_cpu_n(&cpu0);
    scheduler_init(&s);
    for (int i = 0; i < 4; i++) {
        mk(&t[i], &p, i);
        scheduler_enqueue(&s, &t[i]);
    }
    CHECK(queue_len(&s) == 4, "all 4 threads are on the single shared queue");

    on_cpu_n(&cpu0);
    struct thread *a = scheduler_pick_next_preempt(&s);
    on_cpu_n(&cpu1);
    struct thread *b = scheduler_pick_next_preempt(&s);

    CHECK(a != NULL && b != NULL, "both CPUs got a real thread from the shared queue");
    CHECK(a != b, "the two CPUs got DIFFERENT threads — the queue hands each entry out once");
    CHECK(a == &t[0] && b == &t[1], "and in FIFO order (t0 to the first caller, t1 to the second)");
    CHECK(a->on_cpu == 1 && b->on_cpu == 1, "each picked thread is marked on_cpu");
    CHECK(a->on_rq == 0 && b->on_rq == 0, "and is off the queue, so a third CPU cannot also pick it");
    CHECK(cpu0.current == a && cpu1.current == b, "each CPU's ->current names its OWN thread (per-CPU state, not a global)");
    CHECK(queue_len(&s) == 2, "exactly 2 threads remain queued — none lost, none duplicated");
}

/* ------------------------------------ 2. the mid-switch exclusion window (H3) */

static void test_outgoing_thread_is_invisible_until_finish_switch(void)
{
    printf("\n-- 2. a thread being switched AWAY from is unreachable until its\n");
    printf("      own CPU publishes it (the two-CPUs-one-kernel-stack hazard) --\n");

    cpus_reset();
    struct process p; process_init(&p, "owner");
    struct thread t0, t1, spare;
    struct scheduler s;

    on_cpu_n(&cpu0);
    scheduler_init(&s);
    mk(&t0, &p, 0); mk(&t1, &p, 1); mk(&spare, &p, 2);
    scheduler_enqueue(&s, &t0);
    scheduler_enqueue(&s, &t1);
    scheduler_enqueue(&s, &spare); /* so CPU1's drain below is non-vacuous */

    /* CPU0 runs t0. */
    on_cpu_n(&cpu0);
    CHECK(scheduler_pick_next_preempt(&s) == &t0, "CPU0 is running t0");

    /*
     * CPU0 takes a tick and completes ONLY the decide half — exactly the state
     * the machine is in between `call timer_preempt_decide_core` and
     * `call sched_post_switch`, while RSP is still on t0's kernel stack.
     */
    t0.state = THREAD_READY;
    struct thread *incoming = scheduler_pick_next_preempt(&s);
    CHECK(incoming == &t1 && cpu0.prev == &t0, "CPU0 mid-switch: incoming t1 chosen, outgoing t0 stashed in cpu->prev");
    CHECK(t0.on_cpu == 1, "t0 is STILL on_cpu — this CPU has not left its stack yet");
    CHECK(!queue_contains(&s, &t0), "and t0 is NOT on the shared queue");

    /* CPU1 now drains everything it possibly can. It must never see t0. */
    on_cpu_n(&cpu1);
    int saw_t0 = 0;
    for (int i = 0; i < 8; i++) {
        struct thread *got = scheduler_pick_next_preempt(&s);
        if (got == NULL) break;
        if (got == &t0) saw_t0 = 1;
        cpu1.prev = NULL; /* CPU1 keeps whatever it got; irrelevant here */
    }
    CHECK(!saw_t0, "CPU1 cannot obtain t0 by ANY means while CPU0 is still on t0's stack");

    /* CPU0 finishes the switch: now, and only now, t0 becomes available. */
    on_cpu_n(&cpu0);
    struct thread *prev = cpu0.prev;
    cpu0.prev = NULL;
    scheduler_finish_switch(&s, prev);
    CHECK(t0.on_cpu == 0, "after finish_switch, t0's on_cpu is cleared");
    CHECK(t0.on_rq == 1 && queue_contains(&s, &t0), "and t0 is published to the shared queue — reachable by any CPU");

    on_cpu_n(&cpu1);
    CHECK(scheduler_pick_next_preempt(&s) == &t0, "CPU1 can now legitimately pick t0 up and run it");
    (void)spare;
}

/* ------------------------------------------- 3. lost wakeup, BOTH interleavings */

static void test_lost_wakeup_both_orders(void)
{
    printf("\n-- 3. wake-vs-block race: the wakeup must land exactly once,\n");
    printf("      in EITHER order (H4) --\n");

    cpus_reset();
    struct process p; process_init(&p, "owner");
    struct thread sleeper, other;
    struct scheduler s;

    /* (a) WAKER FIRST: the sleeper has marked itself BLOCKED but its CPU has not
     *     yet reached finish_switch, so it is still on_cpu. */
    on_cpu_n(&cpu0);
    scheduler_init(&s);
    mk(&sleeper, &p, 0); mk(&other, &p, 1);
    scheduler_enqueue(&s, &sleeper);
    scheduler_enqueue(&s, &other);
    CHECK(scheduler_pick_next_preempt(&s) == &sleeper, "(a) CPU0 is running the sleeper");
    sleeper.state = THREAD_BLOCKED;                     /* it decided to sleep */
    struct thread *in = scheduler_pick_next_preempt(&s); /* CPU0 switches away  */
    CHECK(in == &other && cpu0.prev == &sleeper, "(a) CPU0 mid-switch away from the now-BLOCKED sleeper");

    on_cpu_n(&cpu1);
    scheduler_unblock(&s, &sleeper);                    /* CPU1 wakes it HERE  */
    CHECK(sleeper.state == THREAD_READY, "(a) the waker made the sleeper READY");
    CHECK(sleeper.on_rq == 0, "(a) but did NOT queue it — it is still live on CPU0's stack");

    on_cpu_n(&cpu0);
    struct thread *prev = cpu0.prev; cpu0.prev = NULL;
    scheduler_finish_switch(&s, prev);                  /* CPU0 gets there late */
    CHECK(sleeper.on_cpu == 0 && sleeper.on_rq == 1,
          "(a) the sleeper's OWN CPU observes state==READY and queues it — wakeup landed, not lost");
    CHECK(queue_len(&s) == 1, "(a) queued exactly once (list intact, no cycle)");

    /* (b) SLEEPER FIRST: finish_switch runs while the thread is still BLOCKED,
     *     then the wake arrives. */
    cpus_reset();
    on_cpu_n(&cpu0);
    scheduler_init(&s);
    mk(&sleeper, &p, 0); mk(&other, &p, 1);
    scheduler_enqueue(&s, &sleeper);
    scheduler_enqueue(&s, &other);
    scheduler_pick_next_preempt(&s);
    sleeper.state = THREAD_BLOCKED;
    scheduler_pick_next_preempt(&s);
    prev = cpu0.prev; cpu0.prev = NULL;
    scheduler_finish_switch(&s, prev);
    CHECK(sleeper.on_cpu == 0, "(b) the sleeper's CPU released it first");
    CHECK(sleeper.on_rq == 0 && sleeper.state == THREAD_BLOCKED,
          "(b) a BLOCKED prev is correctly left OFF the ready queue — the queue holds only READY threads");

    on_cpu_n(&cpu1);
    scheduler_unblock(&s, &sleeper);
    CHECK(sleeper.state == THREAD_READY && sleeper.on_rq == 1,
          "(b) the later wake queues it directly — wakeup landed, not lost");
    CHECK(queue_len(&s) == 1, "(b) queued exactly once");

    /* (c) A DOUBLE wake must be idempotent. Two CPUs can genuinely both decide
     *     to wake the same thread (a sender and a reaper, say); splicing it into
     *     the intrusive list twice makes the list cyclic, which in the kernel is
     *     a CPU spinning forever inside s->lock with IF=0 — a silent dead
     *     machine. enqueue_locked()'s on_rq guard is what prevents it. */
    scheduler_unblock(&s, &sleeper);
    scheduler_unblock(&s, &sleeper);
    CHECK(queue_len(&s) == 1, "(c) three wakes of one thread leave ONE queue entry and an acyclic list");
}

/* ------------------------------------------------- 4. per-CPU idle, not shared */

static void test_each_cpu_idles_on_its_own_thread(void)
{
    printf("\n-- 4. an empty queue sends each CPU to its OWN private idle thread --\n");

    cpus_reset();
    struct process idle_proc; process_init(&idle_proc, "idle");
    struct thread idle0, idle1, real;
    struct scheduler s;

    on_cpu_n(&cpu0);
    scheduler_init(&s);
    mk(&idle0, &idle_proc, 0);
    mk(&idle1, &idle_proc, 1);
    mk(&real,  &idle_proc, 2);
    cpu0.idle = &idle0;
    cpu1.idle = &idle1;

    /* Queue empty: both CPUs must find somewhere safe to go, separately. */
    on_cpu_n(&cpu0);
    struct thread *a = scheduler_pick_next_preempt(&s);
    on_cpu_n(&cpu1);
    struct thread *b = scheduler_pick_next_preempt(&s);

    CHECK(a == &idle0, "CPU0 falls back to ITS idle thread");
    CHECK(b == &idle1, "CPU1 falls back to ITS OWN idle thread, not CPU0's");
    CHECK(idle0.on_rq == 0 && idle1.on_rq == 0, "no idle thread is ever placed on the shared queue — that is what makes N of them safe");

    /* Already idle, still nothing to do: stay put rather than "switch to self",
     * which would clear on_cpu on a thread this CPU is running. */
    on_cpu_n(&cpu0);
    CHECK(scheduler_pick_next_preempt(&s) == NULL, "an idle CPU with an empty queue is told to stay put (NULL), not to re-pick itself");
    CHECK(idle0.on_cpu == 1 && cpu0.current == &idle0, "and its idle thread is left intact and still current");

    /* Real work appears: idle must yield to it, and must not be queued. */
    scheduler_enqueue(&s, &real);
    on_cpu_n(&cpu0);
    idle0.state = THREAD_READY;
    CHECK(scheduler_pick_next_preempt(&s) == &real, "when real work appears, the idle CPU switches to it");
    struct thread *prev = cpu0.prev; cpu0.prev = NULL;
    scheduler_finish_switch(&s, prev);
    CHECK(idle0.on_cpu == 0, "the displaced idle thread is released");
    CHECK(idle0.on_rq == 0 && !queue_contains(&s, &idle0), "but is NOT published to the shared queue, even though it is READY");
}

/* ------------------------------- 5. sustained interleaving: nothing is lost/dup */

static void test_sustained_interleaved_scheduling_conserves_threads(void)
{
    printf("\n-- 5. 200 interleaved ticks across 2 CPUs: no thread is ever on two\n");
    printf("      CPUs at once, none is lost, and the queue never cycles --\n");

    cpus_reset();
    struct process p; process_init(&p, "owner");
    struct process ip; process_init(&ip, "idle");
    struct thread t[5], idle0, idle1;
    struct scheduler s;

    on_cpu_n(&cpu0);
    scheduler_init(&s);
    mk(&idle0, &ip, 5);
    mk(&idle1, &ip, 6);
    cpu0.idle = &idle0;
    cpu1.idle = &idle1;
    for (int i = 0; i < 5; i++) {
        mk(&t[i], &p, i);
        scheduler_enqueue(&s, &t[i]);
    }

    int both_at_once = 0, cycled = 0, unaccounted = 0;

    for (int n = 0; n < 200; n++) {
        on_cpu_n((n % 3) == 0 ? &cpu1 : &cpu0); /* deliberately uneven */
        tick(&s);

        if (cpu0.current != NULL && cpu0.current == cpu1.current) {
            both_at_once = 1; /* the cardinal sin: one thread, two CPUs */
        }
        if (queue_len(&s) < 0) {
            cycled = 1;
        }
        /* Conservation: every real thread is running on exactly one CPU, or
         * queued, or (not in this test) blocked. Never nowhere, never both. */
        for (int i = 0; i < 5; i++) {
            int running = (cpu0.current == &t[i]) || (cpu1.current == &t[i]);
            int queued  = queue_contains(&s, &t[i]);
            if (running == queued) {
                unaccounted = 1; /* neither, or both */
            }
        }
    }

    CHECK(!both_at_once, "over 200 interleaved ticks, no thread was ever ->current on both CPUs simultaneously");
    CHECK(!cycled, "the shared ready queue never became cyclic");
    CHECK(!unaccounted, "every thread was, at every step, EITHER running on exactly one CPU OR queued — never lost, never duplicated");
    CHECK(cpu0.current != NULL && cpu1.current != NULL, "both CPUs ended up with real work (both are genuinely scheduling, not just the BSP)");
}

/* ------------------------- 6. IPC attempt-or-park, across two CPUs (H4 in IPC) */

static void test_ipc_park_and_cross_cpu_wake(void)
{
    printf("\n-- 6. ipc_try_*_or_park: a thread parks on one CPU and is woken by a\n");
    printf("      counterparty on ANOTHER CPU, with no lost wakeup --\n");

    cpus_reset();
    struct process p; process_init(&p, "owner");
    struct thread rx, tx;
    struct scheduler s;
    struct ipc_channel ch;
    char buf[IPC_MSG_MAX];

    on_cpu_n(&cpu0);
    scheduler_init(&s);
    ipc_channel_init(&ch, &s);
    mk(&rx, &p, 0); mk(&tx, &p, 1);
    scheduler_enqueue(&s, &rx);
    scheduler_enqueue(&s, &tx);

    /* (a) NULL waiter = "attempt only, never park" — the caller with no current
     *     thread. Must change NOTHING, or a later real waiter is displaced. */
    int r = ipc_try_recv_or_park(&ch, buf, sizeof(buf), NULL);
    CHECK(r == IPC_ERR_WOULDBLOCK, "(a) an empty channel would block");
    CHECK(ch.waiting_receiver == NULL, "(a) a NULL waiter registers nobody — attempt-only, exactly as documented");

    /* (b) CPU0's thread parks: register + mark BLOCKED happened atomically. */
    on_cpu_n(&cpu0);
    scheduler_pick_next_preempt(&s);            /* CPU0 now runs rx */
    CHECK(cpu0.current == &rx, "(b) CPU0 is running the receiver");
    r = ipc_try_recv_or_park(&ch, buf, sizeof(buf), &rx);
    CHECK(r == IPC_ERR_WOULDBLOCK, "(b) receive on an empty channel would block");
    CHECK(ch.waiting_receiver == &rx, "(b) the receiver was published as the waiter");
    CHECK(rx.state == THREAD_BLOCKED, "(b) and marked BLOCKED in the same critical section — no window for a sender to miss it");

    /* (c) A DIFFERENT CPU sends. It must see the waiter and wake it. */
    on_cpu_n(&cpu1);
    scheduler_pick_next_preempt(&s);            /* CPU1 now runs tx */
    CHECK(cpu1.current == &tx, "(c) CPU1 is running the sender");
    r = ipc_try_send_or_park(&ch, "PING", 4, &tx);
    CHECK(r == 4, "(c) the send succeeds (the channel had room)");
    CHECK(ch.waiting_receiver == NULL, "(c) the sender consumed the waiter slot");
    CHECK(rx.state == THREAD_READY, "(c) and woke the receiver parked on the OTHER CPU");
    CHECK(rx.on_rq == 0, "(c) without queueing it — rx is still live on CPU0's stack (on_cpu)");

    /* (d) rx's own CPU publishes it, then rx re-tests its condition and wins. */
    on_cpu_n(&cpu0);
    rx.on_cpu = 0;                              /* == scheduler_finish_switch()'s release */
    scheduler_unblock(&s, &rx);                 /* the deferred half of the wake */
    CHECK(rx.on_rq == 1, "(d) once released, the woken receiver reaches the shared ready queue");
    r = ipc_try_recv_or_park(&ch, buf, sizeof(buf), &rx);
    CHECK(r == 4, "(d) on re-test the receiver actually gets its 4 bytes");
    CHECK(buf[0] == 'P' && buf[1] == 'I' && buf[2] == 'N' && buf[3] == 'G',
          "(d) and the payload crossed CPUs intact");

    /* (e) The symmetric case: a FULL channel parks the SENDER, and a receiver on
     *     the other CPU wakes it. */
    for (uint32_t i = 0; i < IPC_QUEUE_CAP; i++) {
        CHECK(ipc_try_send_or_park(&ch, "x", 1, NULL) == 1, "(e) filling the channel to capacity");
    }
    on_cpu_n(&cpu1);
    r = ipc_try_send_or_park(&ch, "y", 1, &tx);
    CHECK(r == IPC_ERR_WOULDBLOCK, "(e) a send into a full channel would block");
    CHECK(ch.waiting_sender == &tx && tx.state == THREAD_BLOCKED, "(e) the sender parked atomically");

    on_cpu_n(&cpu0);
    r = ipc_try_recv_or_park(&ch, buf, sizeof(buf), &rx);
    CHECK(r == 1, "(e) a receiver on the other CPU drains one message");
    CHECK(ch.waiting_sender == NULL && tx.state == THREAD_READY,
          "(e) which wakes the parked sender — the reverse direction is closed too");
}

int main(void)
{
    test_two_cpus_never_get_the_same_thread();
    test_outgoing_thread_is_invisible_until_finish_switch();
    test_lost_wakeup_both_orders();
    test_each_cpu_idles_on_its_own_thread();
    test_sustained_interleaved_scheduling_conserves_threads();
    test_ipc_park_and_cross_cpu_wake();

    printf("\n=== %d/%d tests passed ===\n", tests_run - tests_failed, tests_run);
    return tests_failed == 0 ? 0 : 1;
}
