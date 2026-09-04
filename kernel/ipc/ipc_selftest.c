/*
 * kernel/ipc/ipc_selftest.c
 *
 * v0.4 F-E runtime acceptance self-test: prove a message crosses a PROCESS
 * BOUNDARY through a genuine block-then-wake.
 *
 * Why this is a separate file from channel.c: channel.c is deliberately
 * hardware-free (host-unit-testable). This file is the opposite — it drives
 * real kernel threads on PMM-backed stacks, uses the real cooperative
 * context_switch(), and writes serial evidence. It is NOT host-testable and is
 * proven only by a real QEMU boot, the same standing boundary as
 * usermode_selftest() / vmm_selftest().
 *
 * *** Mechanism choice (load-bearing, ties directly to the Stage F ADR). ***
 * This self-test uses ONLY the COOPERATIVE switch mechanism (context_switch(),
 * context.h / context_switch.asm), driven with interrupts MASKED (kernel_main()
 * has not issued `sti` yet when this runs). It never touches the PREEMPTIVE
 * path (timer_isr.asm / preempt_rsp). thread.h documents that a thread's
 * context.rsp (cooperative) and preempt_rsp (preemptive) are two genuinely
 * different mechanisms, "deliberately not unified," and that mixing both on the
 * same thread within one scenario is explicitly DEFERRED, not solved. F-E
 * respects that line exactly: blocking IPC here is built on the cooperative
 * mechanism alone. IPC exposed to preemption / reentrant syscalls is an F-F (or
 * later) concern and is documented as out of F-E's scope, not silently implied.
 *
 * A useful side effect: the live kernel's preemption demo exercises only the
 * preemptive path, so context_switch.asm had never actually RUN in the live
 * kernel before now (only its host twin was proven). This self-test is its
 * first live-kernel runtime exercise.
 *
 * The scenario (receiver-first, so the block/wake path is the ONLY way the
 * message can be delivered):
 *   1. main context enqueues receiver B (proc B) then sender A (proc A), and
 *      cooperatively switches to the first ready thread (B).
 *   2. B calls ipc_recv() on an EMPTY channel -> blocks -> context-switches
 *      away to A. (B is now suspended INSIDE ipc_recv.)
 *   3. A calls ipc_send() -> copies the message in -> wakes B (marks it ready)
 *      -> A exits -> scheduler switches to the only ready thread, B.
 *   4. B resumes inside ipc_recv(), re-checks, dequeues the message, prints it,
 *      exits -> switches back to the main context.
 *   5. main evaluates the result and prints PASS/FAIL.
 * The serial ordering — A's "sending" line appearing AFTER B's "about to recv"
 * line and BEFORE B's "woke up" line — is unfakeable evidence B genuinely
 * blocked and waited for a thread in a different process.
 */

#include "channel.h"
#include "../proc/process.h"
#include "../proc/thread.h"
#include "../proc/scheduler.h"
#include "../arch/x86_64/cpu/context.h"
#include "../drivers/serial.h"
#include <stdint.h>
#include <stddef.h>

/* The message A sends to B. Content is arbitrary but chosen to read as an
 * obvious cross-process hand-off in the serial log. Fits within IPC_MSG_MAX. */
#define IPC_TEST_TEXT "ping: sender-proc -> receiver-proc"
static const char ipc_test_msg[] = IPC_TEST_TEXT;
#define IPC_TEST_LEN ((uint32_t)(sizeof(ipc_test_msg) - 1)) /* exclude the NUL */

/* Two processes -> a real boundary; one thread each. */
static struct process   ipc_proc_a; /* sender's process   */
static struct process   ipc_proc_b; /* receiver's process */
static struct scheduler ipc_sched;
static struct thread    ipc_thread_a;
static struct thread    ipc_thread_b;
static struct ipc_channel ipc_chan;

/* The kernel_main execution context, saved on the first switch-in so the last
 * thread can hand control back here (same pattern as the scheduler integration
 * test's ctx_main). */
static struct cpu_context ipc_ctx_main;

/* Results recorded by the thread bodies for main() to evaluate. Marked
 * volatile: they are written by one thread and read by the main context after a
 * context switch, and must not be optimized into a register that doesn't
 * survive the switch. */
static volatile int ipc_send_result = -999;
static volatile int ipc_recv_result = -999;
static volatile int ipc_content_ok  = 0;

/*
 * Receiver, running in ipc_proc_b. Runs FIRST, finds the channel empty, and
 * blocks inside ipc_recv() — genuinely leaving the CPU — until the sender wakes
 * it. It is the LAST thread standing, so after exiting it hands control back to
 * the saved main context (see the integration test for this exact idiom).
 */
static void ipc_body_receiver(void)
{
    char buf[IPC_MSG_MAX];

    serial_write("[ipc]   B(recv): channel is empty -> calling ipc_recv() (expect to BLOCK here)\n");
    int n = ipc_recv(&ipc_chan, buf, sizeof buf);
    serial_write("[ipc]   B(recv): WOKE UP; ipc_recv() returned ");
    serial_write_dec64((uint64_t)(n < 0 ? 0 : n));
    serial_write(" byte(s): \"");
    if (n > 0) {
        serial_write_len(buf, (uint64_t)n);
    }
    serial_write("\"\n");

    ipc_recv_result = n;

    /* Verify the delivered bytes match what A sent, via a volatile byte compare
     * (same anti-memcpy/memcmp discipline as channel.c's copy). */
    int match = (n == (int)IPC_TEST_LEN);
    if (match) {
        const volatile char *got = (const volatile char *)buf;
        const volatile char *exp = (const volatile char *)ipc_test_msg;
        for (int i = 0; i < n; i++) {
            if (got[i] != exp[i]) { match = 0; break; }
        }
    }
    ipc_content_ok = match;

    scheduler_thread_exit(&ipc_sched);
    /* Last thread standing: nothing else is ready, so scheduler_thread_exit()
     * returned without switching. Hand control back to the main context. */
    context_switch(&ipc_thread_b.context, &ipc_ctx_main);

    /* Truly unreachable: main is never re-entered pointing back here. */
    for (;;) { }
}

/*
 * Sender, running in ipc_proc_a. Runs SECOND (after B has already blocked),
 * sends the message — which wakes B — then exits, at which point the scheduler
 * switches to B (the only ready thread). Never the last thread standing, so its
 * trailing context_switch() is an unreachable backstop, kept only for symmetry
 * with the receiver body.
 */
static void ipc_body_sender(void)
{
    serial_write("[ipc]   A(send): now running (B must already be blocked in recv); sending ");
    serial_write_dec64((uint64_t)IPC_TEST_LEN);
    serial_write(" byte(s) to B\n");

    int rc = ipc_send(&ipc_chan, ipc_test_msg, IPC_TEST_LEN);
    ipc_send_result = rc;

    serial_write("[ipc]   A(send): ipc_send() returned ");
    serial_write_dec64((uint64_t)(rc < 0 ? 0 : rc));
    serial_write("; A now exiting (this hands the CPU to the woken B)\n");

    scheduler_thread_exit(&ipc_sched); /* -> switches to B; does not return here */
    context_switch(&ipc_thread_a.context, &ipc_ctx_main); /* unreachable backstop */
    for (;;) { }
}

void ipc_selftest(void)
{
    serial_write("[ipc] === v0.4 F-E: blocking cross-process IPC self-test "
                 "(cooperative context_switch, interrupts masked) ===\n");

    process_init(&ipc_proc_a, "ipc-sender");
    process_init(&ipc_proc_b, "ipc-receiver");
    scheduler_init(&ipc_sched);
    ipc_channel_init(&ipc_chan, &ipc_sched);

    serial_write("[ipc] sender process id = ");
    serial_write_dec64(ipc_proc_a.id);
    serial_write(", receiver process id = ");
    serial_write_dec64(ipc_proc_b.id);
    serial_write("  (distinct ids => a genuine process boundary)\n");

    /* PMM-backed kernel stacks (thread_create), not host arrays — a real kernel
     * thread needs real allocated, HHDM-mapped kernel memory, exactly like the
     * preemption demo. */
    if (!thread_create(&ipc_thread_b, &ipc_proc_b) ||
        !thread_create(&ipc_thread_a, &ipc_proc_a)) {
        serial_write("[ipc] FAIL: thread_create() could not allocate a kernel stack "
                     "(PMM exhausted?) — aborting self-test\n");
        return;
    }

    thread_prepare_entry(&ipc_thread_b, ipc_body_receiver);
    thread_prepare_entry(&ipc_thread_a, ipc_body_sender);

    /* Enqueue the RECEIVER first so it runs first and blocks on the empty
     * channel; the sender runs second and wakes it. This ordering is precisely
     * what makes the block/wake path the ONLY way the message can be delivered
     * — if blocking were faked, the receiver would either spin or read garbage,
     * not print A's exact bytes after A ran. */
    scheduler_enqueue(&ipc_sched, &ipc_thread_b);
    scheduler_enqueue(&ipc_sched, &ipc_thread_a);

    struct thread *first = scheduler_pick_next(&ipc_sched); /* == receiver B */
    context_switch(&ipc_ctx_main, &first->context);

    /* --- back in the kernel_main context: the whole excursion is complete --- */
    serial_write("[ipc] control returned to kernel_main context; evaluating result\n");

    int ok = 1;
    if (ipc_thread_a.state != THREAD_TERMINATED) {
        ok = 0; serial_write("[ipc]   FAIL: sender thread did not reach THREAD_TERMINATED\n");
    }
    if (ipc_thread_b.state != THREAD_TERMINATED) {
        ok = 0; serial_write("[ipc]   FAIL: receiver thread did not reach THREAD_TERMINATED\n");
    }
    if (ipc_send_result != (int)IPC_TEST_LEN) {
        ok = 0; serial_write("[ipc]   FAIL: ipc_send() did not return the sent length\n");
    }
    if (ipc_recv_result != (int)IPC_TEST_LEN) {
        ok = 0; serial_write("[ipc]   FAIL: ipc_recv() did not return the message length\n");
    }
    if (!ipc_content_ok) {
        ok = 0; serial_write("[ipc]   FAIL: received bytes did not match the sent message\n");
    }
    if (ipc_proc_a.id == ipc_proc_b.id) {
        ok = 0; serial_write("[ipc]   FAIL: sender and receiver share a process id (no boundary)\n");
    }
    if (ipc_thread_a.owner != &ipc_proc_a || ipc_thread_b.owner != &ipc_proc_b) {
        ok = 0; serial_write("[ipc]   FAIL: a thread was not owned by its intended process\n");
    }

    if (ok) {
        serial_write("[ipc] PASS: receiver BLOCKED on an empty channel; a sender in a "
                     "DIFFERENT process delivered a message; the receiver WOKE and read it "
                     "intact — the message crossed a real process boundary.\n");
    } else {
        serial_write("[ipc] FAIL: cross-process blocking IPC self-test did not meet its "
                     "acceptance criteria.\n");
    }

    /* Both threads are now TERMINATED and off-CPU (we are on the kernel_main
     * stack, not theirs), so their PMM-backed stacks are safe to reclaim. This
     * also returns the two pages to the pool before the preemption demo runs. */
    thread_destroy(&ipc_thread_a);
    thread_destroy(&ipc_thread_b);
}
