/*
 * tests/kernel/test_ipc.c
 *
 * v0.4 F-E host unit test for the IPC channel (kernel/ipc/channel.c) — the REAL
 * production code, linked against the real scheduler, thread, and process code
 * and the host context_switch twin (context_switch_host_verify.S), exactly like
 * test_scheduler_integration.c. This is a real test of real logic (rule 3): it
 * exercises the ring-buffer FIFO/wrap/truncation arithmetic AND both blocking
 * paths (recv-blocks-on-empty and send-blocks-on-full) with genuine context
 * switches between threads in different processes.
 *
 * What it does NOT and CANNOT cover: the live cross-process delivery under a
 * real boot — that is what ipc_selftest() proves in QEMU. Here, "different
 * process" is real (distinct struct process owners) and the context switches
 * are real (the host twin), but there is no privilege boundary on the host;
 * this suite does not pretend otherwise.
 *
 * Build/run (see Makefile `test` target):
 *   gcc -Wall -Wextra -Ikernel/include -o build/test_ipc \
 *       tests/kernel/test_ipc.c tests/kernel/context_switch_host_verify.S \
 *       kernel/ipc/channel.c kernel/proc/scheduler.c kernel/proc/thread.c \
 *       kernel/proc/process.c kernel/mm/pmm.c
 *   build/test_ipc
 */

#include <stdio.h>
#include <string.h>
#include <stdint.h>

#include "../../kernel/ipc/channel.h"
#include "../../kernel/proc/process.h"
#include "../../kernel/proc/thread.h"
#include "../../kernel/include/cpu_local.h"
#include "../../kernel/proc/scheduler.h"
#include "../../kernel/include/cpu_local.h"
#include "../../kernel/arch/x86_64/cpu/context.h"

// Mock serial for host tests
void serial_write(const char *msg) { (void)msg; }
void serial_write_hex64(uint64_t val) { (void)val; }
void serial_write_dec64(uint64_t val) { (void)val; }

static int checks   = 0;
static int failures = 0;

#define CHECK(cond, msg)                                                   \
    do {                                                                   \
        checks++;                                                          \
        if (cond) {                                                        \
            printf("  ok   %s\n", (msg));                                  \
        } else {                                                           \
            printf("  FAIL %s\n", (msg));                                  \
            failures++;                                                    \
        }                                                                  \
    } while (0)

/* Shared trace buffer for the threaded scenarios (records ordering). */
static char trace[64];
static int  trace_len = 0;
static void trace_reset(void) { trace_len = 0; trace[0] = '\0'; }
static void trace_append(char c) { trace[trace_len++] = c; trace[trace_len] = '\0'; }

/* ------------------------------------------------------------------------- */
/* Scenario 0: pure ring-buffer logic — no blocking, no threads.             */
/* recv is only ever called on a non-empty channel and send never fills it,  */
/* so the scheduler is never entered (current stays NULL). This isolates the */
/* FIFO ordering, wrap-around, truncation, and too-big-message arithmetic.   */
/* ------------------------------------------------------------------------- */
static void scenario_pure_ring_buffer(void)
{
    printf("-- scenario 0: pure ring buffer (FIFO, wrap, truncation, bounds) --\n");

    struct scheduler   s;
    struct ipc_channel ch;
    scheduler_init(&s);
    ipc_channel_init(&ch, &s);

    char buf[IPC_MSG_MAX];

    /* Too-large message is refused, not truncated. */
    CHECK(ipc_send(&ch, "x", IPC_MSG_MAX + 1) == IPC_ERR_TOOBIG,
          "ipc_send rejects len > IPC_MSG_MAX with IPC_ERR_TOOBIG");
    CHECK(ch.count == 0, "rejected oversized send did not enqueue anything");

    /* NULL-argument guards. */
    CHECK(ipc_send(NULL, "x", 1) == IPC_ERR_INVAL, "ipc_send(NULL channel) -> IPC_ERR_INVAL");
    CHECK(ipc_recv(&ch, NULL, 8) == IPC_ERR_INVAL, "ipc_recv(NULL buffer) -> IPC_ERR_INVAL");

    /* FIFO order across three messages. */
    CHECK(ipc_send(&ch, "m0", 2) == 2, "send m0 -> 2 bytes");
    CHECK(ipc_send(&ch, "m1", 2) == 2, "send m1 -> 2 bytes");
    CHECK(ipc_send(&ch, "m2", 2) == 2, "send m2 -> 2 bytes");
    CHECK(ch.count == 3, "three buffered messages");

    memset(buf, 0, sizeof buf);
    CHECK(ipc_recv(&ch, buf, sizeof buf) == 2 && buf[0] == 'm' && buf[1] == '0',
          "recv returns m0 first (FIFO)");
    memset(buf, 0, sizeof buf);
    CHECK(ipc_recv(&ch, buf, sizeof buf) == 2 && buf[1] == '1', "recv returns m1 second");
    memset(buf, 0, sizeof buf);
    CHECK(ipc_recv(&ch, buf, sizeof buf) == 2 && buf[1] == '2', "recv returns m2 third");
    CHECK(ch.count == 0, "channel empty after draining all three");

    /* Truncation: a message longer than maxlen delivers exactly maxlen bytes
     * and reports that count; the rest of the message is consumed/discarded. */
    CHECK(ipc_send(&ch, "hello", 5) == 5, "send 'hello' -> 5 bytes");
    memset(buf, 0, sizeof buf);
    CHECK(ipc_recv(&ch, buf, 3) == 3 && buf[0] == 'h' && buf[1] == 'e' && buf[2] == 'l',
          "recv with maxlen=3 truncates to 'hel' and returns 3");
    CHECK(ch.count == 0, "truncated recv still consumed the whole message");

    /* Wrap-around: head is no longer 0 now, so filling to capacity forces the
     * (head+count) % CAP tail index to wrap. Fill CAP, drain CAP, verify FIFO
     * survives the wrap. */
    CHECK(IPC_QUEUE_CAP == 4u, "test assumes IPC_QUEUE_CAP == 4");
    CHECK(ipc_send(&ch, "a", 1) == 1, "fill a");
    CHECK(ipc_send(&ch, "b", 1) == 1, "fill b");
    CHECK(ipc_send(&ch, "c", 1) == 1, "fill c");
    CHECK(ipc_send(&ch, "d", 1) == 1, "fill d (now at capacity)");
    CHECK(ch.count == IPC_QUEUE_CAP, "channel full at capacity");
    char got[4];
    for (int i = 0; i < 4; i++) { memset(buf, 0, sizeof buf); ipc_recv(&ch, buf, sizeof buf); got[i] = buf[0]; }
    CHECK(got[0] == 'a' && got[1] == 'b' && got[2] == 'c' && got[3] == 'd',
          "FIFO order preserved across ring wrap-around");
}

/* ------------------------------------------------------------------------- */
/* Scenario 3 (defined here, run second): the NON-BLOCKING primitives         */
/* ipc_try_send/ipc_try_recv in isolation — no threads, no context switches.  */
/* These are the cores the ring-3 syscall path builds its preemptive halt-    */
/* spin block on (it cannot use the cooperative ipc_send/ipc_recv), so their   */
/* contract is proven directly: WOULDBLOCK on full/empty WITHOUT blocking, and */
/* the wake-the-counterparty bookkeeping fires and clears the waiter slot.     */
/* ------------------------------------------------------------------------- */
static void scenario_nonblocking_primitives(void)
{
    printf("-- scenario 3: non-blocking ipc_try_send/ipc_try_recv (WOULDBLOCK + wake) --\n");

    struct scheduler   s;
    struct ipc_channel ch;
    scheduler_init(&s);
    ipc_channel_init(&ch, &s);
    char buf[IPC_MSG_MAX];

    /* Empty channel: try_recv must report WOULDBLOCK and NOT touch the buffer. */
    CHECK(ipc_try_recv(&ch, buf, sizeof buf) == IPC_ERR_WOULDBLOCK,
          "ipc_try_recv on empty channel returns IPC_ERR_WOULDBLOCK (does not block)");
    CHECK(ch.count == 0, "failed try_recv left the channel untouched");

    /* Validation still applies to the try-primitives. */
    CHECK(ipc_try_send(&ch, "x", IPC_MSG_MAX + 1) == IPC_ERR_TOOBIG, "ipc_try_send rejects oversized");
    CHECK(ipc_try_send(NULL, "x", 1) == IPC_ERR_INVAL, "ipc_try_send(NULL) -> IPC_ERR_INVAL");
    CHECK(ipc_try_recv(&ch, NULL, 8) == IPC_ERR_INVAL, "ipc_try_recv(NULL buf) -> IPC_ERR_INVAL");

    /* Fill to capacity with try_send, then the next try_send WOULDBLOCKs. */
    CHECK(ipc_try_send(&ch, "0", 1) == 1, "try_send 0");
    CHECK(ipc_try_send(&ch, "1", 1) == 1, "try_send 1");
    CHECK(ipc_try_send(&ch, "2", 1) == 1, "try_send 2");
    CHECK(ipc_try_send(&ch, "3", 1) == 1, "try_send 3 (now full)");
    CHECK(ch.count == IPC_QUEUE_CAP, "channel full after four try_sends");
    CHECK(ipc_try_send(&ch, "4", 1) == IPC_ERR_WOULDBLOCK,
          "ipc_try_send on full channel returns IPC_ERR_WOULDBLOCK (does not block)");
    CHECK(ch.count == IPC_QUEUE_CAP, "failed try_send did not overwrite or grow the buffer");

    /*
     * Wake bookkeeping in isolation: pretend a receiver is parked on this
     * channel (as the ring-3 recv path would leave it before halting). A
     * try_recv that frees a slot must (a) clear waiting_sender if set, and a
     * try_send that fills an empty slot must (b) clear waiting_receiver and mark
     * that thread READY + enqueue it — the exact wake the halt-spin relies on.
     */
    struct process p_recv;
    struct thread  t_recv;
    process_init(&p_recv, "parked-receiver");
    /* A thread struct that is NOT currently running/queued, marked BLOCKED as if
     * it had parked itself in the recv path. thread_init needs a stack; give it a
     * real host buffer (never executed — we only inspect state/queue linkage). */
    static uint8_t parked_stack[4096];
    thread_init(&t_recv, &p_recv, parked_stack, sizeof parked_stack);
    t_recv.state = THREAD_BLOCKED;

    /* Drain the full channel down to empty so a subsequent send has a waiter to wake. */
    for (int i = 0; i < (int)IPC_QUEUE_CAP; i++) { ipc_try_recv(&ch, buf, sizeof buf); }
    CHECK(ch.count == 0, "channel drained empty");

    ch.waiting_receiver = &t_recv;
    int r = ipc_try_send(&ch, "wake", 4);
    CHECK(r == 4, "try_send into empty channel with a parked receiver succeeds");
    CHECK(ch.waiting_receiver == NULL, "the parked receiver's waiter slot was cleared by the send");
    CHECK(t_recv.state == THREAD_READY, "the parked receiver was marked READY (woken)");
    CHECK(scheduler_pick_next(&s) == &t_recv,
          "the woken receiver is now the next runnable thread on the ready queue");
}

/* ------------------------------------------------------------------------- */
/* Scenario 1: recv blocks on an empty channel; a sender in a DIFFERENT       */
/* process wakes it. Mirrors the QEMU self-test, on the host twin.            */
/* ------------------------------------------------------------------------- */
static struct process   s1_proc_a, s1_proc_b;
static struct scheduler s1_sched;
static struct thread    s1_a, s1_b;
static struct ipc_channel s1_chan;
static struct cpu_context s1_ctx_main;
static uint8_t s1_stack_a[65536];
static uint8_t s1_stack_b[65536];
static volatile int s1_recv_n = -999;
static volatile int s1_send_n = -999;
static char s1_recv_buf[IPC_MSG_MAX];

static void s1_receiver(void)
{
    char buf[IPC_MSG_MAX];
    trace_append('B');                         /* about to recv (will block) */
    int n = ipc_recv(&s1_chan, buf, sizeof buf);
    trace_append('b');                         /* woke up */
    s1_recv_n = n;
    for (int i = 0; i < n && i < (int)IPC_MSG_MAX; i++) s1_recv_buf[i] = buf[i];
    scheduler_thread_exit(&s1_sched);
    context_switch(&s1_b.context, &s1_ctx_main); /* last thread -> back to main */
    for (;;) { }
}

static void s1_sender(void)
{
    trace_append('A');                         /* sending */
    s1_send_n = ipc_send(&s1_chan, "cross-proc-hi", 13);
    trace_append('a');                         /* sent */
    scheduler_thread_exit(&s1_sched);          /* -> switches to woken B */
    context_switch(&s1_a.context, &s1_ctx_main); /* unreachable backstop */
    for (;;) { }
}

static void scenario_recv_blocks_on_empty(void)
{
    printf("-- scenario 1: recv blocks on empty; cross-process sender wakes it --\n");
    trace_reset();

    process_init(&s1_proc_a, "s1-sender");
    process_init(&s1_proc_b, "s1-receiver");
    scheduler_init(&s1_sched);
    ipc_channel_init(&s1_chan, &s1_sched);

    thread_init(&s1_b, &s1_proc_b, s1_stack_b, sizeof s1_stack_b);
    thread_init(&s1_a, &s1_proc_a, s1_stack_a, sizeof s1_stack_a);
    thread_prepare_entry(&s1_b, s1_receiver);
    thread_prepare_entry(&s1_a, s1_sender);

    scheduler_enqueue(&s1_sched, &s1_b); /* receiver first */
    scheduler_enqueue(&s1_sched, &s1_a); /* sender second */

    struct thread *first = scheduler_pick_next(&s1_sched);
    context_switch(&s1_ctx_main, &first->context);

    printf("TRACE IS %s\n", trace);
    
    /* Ordering is the proof: B announced it was about to recv, THEN the sender
     * ran to completion (A a), THEN B woke (b). "BAab" can only happen if B
     * really blocked inside ipc_recv and the sender ran in between. */
    CHECK(strcmp(trace, "BAab") == 0, "trace is exactly \"BAab\" (receiver blocked, sender ran, receiver woke)");

    CHECK(s1_send_n == 13, "ipc_send returned 13 (bytes sent)");
    CHECK(s1_recv_n == 13, "ipc_recv returned 13 (bytes received)");
    CHECK(memcmp(s1_recv_buf, "cross-proc-hi", 13) == 0, "received bytes match the sent message");
    CHECK(s1_a.state == THREAD_TERMINATED && s1_b.state == THREAD_TERMINATED,
          "both threads terminated");
    CHECK(s1_proc_a.id != s1_proc_b.id, "sender and receiver are in different processes");
}

/* ------------------------------------------------------------------------- */
/* Scenario 2: send blocks on a FULL channel; a receiver draining one slot    */
/* wakes the blocked sender, which then completes its send.                   */
/* ------------------------------------------------------------------------- */
static struct process   s2_proc_c, s2_proc_d;
static struct scheduler s2_sched;
static struct thread    s2_c, s2_d;
static struct ipc_channel s2_chan;
static struct cpu_context s2_ctx_main;
static uint8_t s2_stack_c[65536];
static uint8_t s2_stack_d[65536];
static volatile int s2_send_n = -999;
static volatile int s2_recv_n = -999;
static char s2_recv_buf[IPC_MSG_MAX];

static void s2_sender(void)  /* proc C: tries to send into a full channel -> blocks */
{
    trace_append('C');                         /* about to send (channel full -> will block) */
    s2_send_n = ipc_send(&s2_chan, "OVERFLOW", 8);
    trace_append('c');                         /* send finally completed after a slot freed */
    scheduler_thread_exit(&s2_sched);
    context_switch(&s2_c.context, &s2_ctx_main); /* last thread -> back to main */
    for (;;) { }
}

static void s2_receiver(void) /* proc D: drains one message, waking C */
{
    char buf[IPC_MSG_MAX];
    trace_append('D');
    int n = ipc_recv(&s2_chan, buf, sizeof buf);
    trace_append('d');
    s2_recv_n = n;
    for (int i = 0; i < n && i < (int)IPC_MSG_MAX; i++) s2_recv_buf[i] = buf[i];
    scheduler_thread_exit(&s2_sched);          /* -> switches to the woken C */
    context_switch(&s2_d.context, &s2_ctx_main); /* unreachable backstop */
    for (;;) { }
}

static void scenario_send_blocks_on_full(void)
{
    printf("-- scenario 2: send blocks on full; receiver draining a slot wakes it --\n");
    trace_reset();

    process_init(&s2_proc_c, "s2-sender");
    process_init(&s2_proc_d, "s2-receiver");
    scheduler_init(&s2_sched);
    ipc_channel_init(&s2_chan, &s2_sched);

    /* Pre-fill to capacity from the main context (current == NULL): none of
     * these blocks, because a send only blocks when the channel is ALREADY full
     * on entry, and the capacity-th send enters with a free slot. */
    CHECK(ipc_send(&s2_chan, "f0", 2) == 2, "prefill f0");
    CHECK(ipc_send(&s2_chan, "f1", 2) == 2, "prefill f1");
    CHECK(ipc_send(&s2_chan, "f2", 2) == 2, "prefill f2");
    CHECK(ipc_send(&s2_chan, "f3", 2) == 2, "prefill f3 (channel now full)");
    CHECK(s2_chan.count == IPC_QUEUE_CAP, "channel is full before the threaded phase");

    thread_init(&s2_c, &s2_proc_c, s2_stack_c, sizeof s2_stack_c);
    thread_init(&s2_d, &s2_proc_d, s2_stack_d, sizeof s2_stack_d);
    thread_prepare_entry(&s2_c, s2_sender);
    thread_prepare_entry(&s2_d, s2_receiver);

    scheduler_enqueue(&s2_sched, &s2_c); /* sender first: it will block on full */
    scheduler_enqueue(&s2_sched, &s2_d); /* receiver second: it drains + wakes C */

    struct thread *first = scheduler_pick_next(&s2_sched);
    context_switch(&s2_ctx_main, &first->context);

    /* "CDdc": C tried to send and blocked; D ran fully (draining one slot and
     * waking C); only THEN did C's send complete. Unfakeable evidence the
     * send-on-full block/wake path fired. */
    CHECK(strcmp(trace, "CDdc") == 0, "trace is exactly \"CDdc\" (sender blocked on full, receiver drained, sender woke)");
    CHECK(s2_recv_n == 2 && memcmp(s2_recv_buf, "f0", 2) == 0, "receiver drained the oldest message f0 (FIFO)");
    CHECK(s2_send_n == 8, "the blocked sender's ipc_send eventually returned 8");
    CHECK(s2_chan.count == IPC_QUEUE_CAP, "channel full again after the sender completed (f1,f2,f3,OVERFLOW)");
    CHECK(s2_c.state == THREAD_TERMINATED && s2_d.state == THREAD_TERMINATED, "both threads terminated");
    CHECK(s2_proc_c.id != s2_proc_d.id, "sender and receiver are in different processes");
}

int main(void)
{
    printf("test_ipc: v0.4 F-E blocking bounded-channel IPC\n");

    scenario_pure_ring_buffer();
    scenario_nonblocking_primitives();
    scenario_recv_blocks_on_empty();
    scenario_send_blocks_on_full();

    printf("test_ipc: %d checks, %d failure(s)\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
