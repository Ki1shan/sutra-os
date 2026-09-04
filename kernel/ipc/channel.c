/*
 * kernel/ipc/channel.c
 *
 * See channel.h. Zero hardware dependency by design: this file implements the
 * ring-buffer bookkeeping and the block/wake DECISIONS, and reaches the CPU
 * only through scheduler_block()/scheduler_unblock()/scheduler_enqueue()
 * (scheduler.h) — the same pure-scheduling-over-a-host-twinned-context_switch
 * layering the rest of kernel/proc uses. That is exactly what makes it
 * host-unit-testable (tests/kernel/test_ipc.c) against the real production code.
 */

#include "channel.h"
#include "../proc/scheduler.h"
#include "../proc/thread.h"
#include "../include/cpu_local.h"
#include "../include/spinlock.h"
#include <stddef.h>
#include <stdint.h>

/*
 * v0.8 SMP: ONE lock over every channel's ring bookkeeping and waiter slots.
 *
 * head/count/slots[] and waiting_sender/waiting_receiver were previously protected
 * by nothing at all: the cooperative callers ran with interrupts masked on the only
 * CPU, and the ring-3 syscall callers ran inside a DPL-3 interrupt gate (IF=0). On
 * N CPUs neither fact synchronises anything — `ch->count++` is a load-modify-store,
 * and two senders on two CPUs computing `tail = (head + count) % CAP` from the same
 * snapshot write the SAME slot and then both increment, so one message is silently
 * overwritten by the other and count claims two.
 *
 * One global lock rather than a per-channel one deliberately: it keeps
 * struct ipc_channel's layout (and therefore channel.h's host-testability, and
 * mock_spinlock.c's no-op substitution) unchanged, and 16 channels shared between a
 * handful of processes is nowhere near contended.
 * ponytail: global IPC lock; move to a spinlock_t inside struct ipc_channel if
 * profiling ever shows senders on different channels serialising on each other.
 *
 * Lock order, never inverted: ipc_lock -> scheduler->lock (the wake paths below
 * call scheduler_unblock() from inside the section). The scheduler never reaches
 * back for ipc_lock.
 */
static spinlock_t ipc_lock = SPINLOCK_INIT;

/*
 * Byte-wise copy through VOLATILE pointers. This is deliberate, not clumsy: at
 * -O2 the freestanding kernel is built with, GCC will happily lower a plain
 * fixed-count copy loop into a call to memcpy — which is NOT linked into this
 * kernel (no libc), so the build would fail to link, or worse, on the host a
 * silently-different code path would run. Every byte-buffer copy in this kernel
 * (serial_write_len, usermode.c's user-program copy) uses this same volatile
 * discipline for the same reason; the ring-buffer message copy is no exception.
 * `nm` on the built kernel is checked to carry no memcpy/memset reference.
 */
static void ipc_copy(void *dst, const void *src, uint32_t len)
{
    volatile uint8_t       *d = (volatile uint8_t *)dst;
    const volatile uint8_t *s = (const volatile uint8_t *)src;
    for (uint32_t i = 0; i < len; i++) {
        d[i] = s[i];
    }
}

void ipc_channel_init(struct ipc_channel *ch, struct scheduler *s)
{
    ch->head  = 0;
    ch->count = 0;
    ch->sched = s;
    ch->waiting_receiver = NULL;
    ch->waiting_sender   = NULL;
}

/*
 * The ring-buffer work itself. Callers must already hold ipc_lock — which is why
 * these exist separately from the public ipc_try_* wrappers: ipc_try_send_or_park()
 * needs the attempt and the parking decision inside ONE critical section, and a
 * spinlock is not recursive.
 */
static int try_send_locked(struct ipc_channel *ch, const void *buf, uint32_t len)
{
    if (ch->count == IPC_QUEUE_CAP) {
        return IPC_ERR_WOULDBLOCK; /* full right now — caller decides whether/how to wait */
    }

    /* Enqueue at the tail: (head + count) mod capacity. */
    uint32_t tail = (ch->head + ch->count) % IPC_QUEUE_CAP;
    ipc_copy(ch->slots[tail].data, buf, len);
    ch->slots[tail].len = len;
    ch->count++;

    /* If a receiver was blocked on an empty channel, it now has a message —
     * wake it. This only marks it READY (enqueues it); it does NOT switch to
     * it. The current (sending) thread keeps running until it next blocks,
     * yields, or exits — at which point the scheduler will pick the woken
     * receiver. Clearing the slot first means a re-checking waiter never double-
     * enqueues. */
    if (ch->waiting_receiver != NULL) {
        struct thread *r = ch->waiting_receiver;
        ch->waiting_receiver = NULL;
        scheduler_unblock(ch->sched, r);
    }

    return (int)len;
}

static int try_recv_locked(struct ipc_channel *ch, void *buf, uint32_t maxlen)
{
    if (ch->count == 0) {
        return IPC_ERR_WOULDBLOCK; /* empty right now — caller decides whether/how to wait */
    }

    /* Dequeue the head message. */
    struct ipc_message *msg = &ch->slots[ch->head];
    uint32_t n = msg->len;
    if (n > maxlen) {
        n = maxlen; /* caller's buffer is smaller — deliver a truncated copy, report the real count copied */
    }
    ipc_copy(buf, msg->data, n);

    ch->head = (ch->head + 1) % IPC_QUEUE_CAP;
    ch->count--;

    /* If a sender was blocked on a full channel, a slot just opened — wake it
     * (mark ready only; see the symmetric note in try_send_locked()). */
    if (ch->waiting_sender != NULL) {
        struct thread *s = ch->waiting_sender;
        ch->waiting_sender = NULL;
        scheduler_unblock(ch->sched, s);
    }

    return (int)n;
}

int ipc_try_send(struct ipc_channel *ch, const void *buf, uint32_t len)
{
    if (ch == NULL || buf == NULL || ch->sched == NULL) {
        return IPC_ERR_INVAL;
    }
    if (len > IPC_MSG_MAX) {
        return IPC_ERR_TOOBIG; /* fixed-size messages — refuse rather than truncate a SEND */
    }

    uint64_t flags = spin_lock_irqsave(&ipc_lock);
    int r = try_send_locked(ch, buf, len);
    spin_unlock_irqrestore(&ipc_lock, flags);
    return r;
}

int ipc_try_recv(struct ipc_channel *ch, void *buf, uint32_t maxlen)
{
    if (ch == NULL || buf == NULL || ch->sched == NULL) {
        return IPC_ERR_INVAL;
    }

    uint64_t flags = spin_lock_irqsave(&ipc_lock);
    int r = try_recv_locked(ch, buf, maxlen);
    spin_unlock_irqrestore(&ipc_lock, flags);
    return r;
}

/*
 * v0.8 SMP: attempt-or-park, atomically. See channel.h.
 *
 * These exist because the ring-3 syscall path CANNOT be built out of ipc_try_*()
 * plus a separate "register myself and halt" step. That sequence has a real lost
 * wakeup on multiple CPUs:
 *
 *   CPU A (sender, channel full)        CPU B (receiver)
 *   ipc_try_send -> WOULDBLOCK
 *   (lock released)
 *                                       ipc_try_recv frees a slot
 *                                       waiting_sender is still NULL -> wakes nobody
 *   waiting_sender = me; BLOCKED
 *   sti; hlt                            <- parked forever, with room available
 *
 * Holding ipc_lock across (retry + register + mark BLOCKED) closes it: the
 * counterparty cannot free a slot and miss the waiter, because publishing the
 * waiter and freeing the slot are now mutually exclusive.
 *
 * `waiter->state = THREAD_BLOCKED` is written here without also taking
 * scheduler->lock, and that is sound rather than sloppy: the only other writers of
 * this thread's state are (a) its OWN CPU's timer ISR, which cannot run — the
 * caller is inside a DPL-3 interrupt gate (IF=0) and spin_lock_irqsave keeps it
 * masked, and (b) scheduler_unblock() from a counterparty, which must first observe
 * the waiting_* slot published here and is therefore serialised behind ipc_lock.
 *
 * Returns exactly what ipc_try_*() would: >= 0 on success (nothing was parked), or
 * IPC_ERR_WOULDBLOCK having ALREADY registered `waiter` and marked it BLOCKED — the
 * caller must then perform its own wait (the syscall path: `sti; hlt; cli`) and
 * call again to re-test. A NULL waiter means "do not park": WOULDBLOCK is returned
 * with no state changed, which is what a caller with no current thread needs.
 */
int ipc_try_send_or_park(struct ipc_channel *ch, const void *buf, uint32_t len,
                         struct thread *waiter)
{
    if (ch == NULL || buf == NULL || ch->sched == NULL) {
        return IPC_ERR_INVAL;
    }
    if (len > IPC_MSG_MAX) {
        return IPC_ERR_TOOBIG;
    }

    uint64_t flags = spin_lock_irqsave(&ipc_lock);
    int r = try_send_locked(ch, buf, len);
    if (r == IPC_ERR_WOULDBLOCK && waiter != NULL) {
        ch->waiting_sender = waiter;
        waiter->state = THREAD_BLOCKED;
    }
    spin_unlock_irqrestore(&ipc_lock, flags);
    return r;
}

int ipc_try_recv_or_park(struct ipc_channel *ch, void *buf, uint32_t maxlen,
                         struct thread *waiter)
{
    if (ch == NULL || buf == NULL || ch->sched == NULL) {
        return IPC_ERR_INVAL;
    }

    uint64_t flags = spin_lock_irqsave(&ipc_lock);
    int r = try_recv_locked(ch, buf, maxlen);
    if (r == IPC_ERR_WOULDBLOCK && waiter != NULL) {
        ch->waiting_receiver = waiter;
        waiter->state = THREAD_BLOCKED;
    }
    spin_unlock_irqrestore(&ipc_lock, flags);
    return r;
}

int ipc_send(struct ipc_channel *ch, const void *buf, uint32_t len)
{
    /* Validate up front so a bad argument returns immediately rather than
     * spinning in the block loop. */
    if (ch == NULL || buf == NULL || ch->sched == NULL) {
        return IPC_ERR_INVAL;
    }
    if (len > IPC_MSG_MAX) {
        return IPC_ERR_TOOBIG;
    }

    /*
     * Block while the buffer is full. A `while`, not an `if`, on purpose: when
     * scheduler_block() returns, this thread has been woken and rescheduled,
     * but it must RE-CHECK the condition (by retrying the send) rather than
     * assume a slot is free — the classic condition-variable discipline. This
     * wrapper waits COOPERATIVELY (scheduler_block -> context_switch); it is the
     * path used by ipc_selftest() and the host unit test. The ring-3 syscall
     * path blocks differently — see the ipc_try_* header note in channel.h.
     *
     * v0.8 SMP: registers the waiter through ipc_try_send_or_park() rather than
     * storing ch->waiting_sender itself, so even this cooperative path publishes
     * the waiter under ipc_lock and cannot miss a concurrent receiver's wake.
     * scheduler_block() re-asserts THREAD_BLOCKED, which is a harmless no-op.
     */
    int r;
    while ((r = ipc_try_send_or_park(ch, buf, len, get_cpu_local()->current))
                == IPC_ERR_WOULDBLOCK) {
        if (get_cpu_local()->current == NULL) {
            break; /* no thread to block — do not spin forever on a full channel */
        }
        scheduler_block(ch->sched);
        /* resumes here once a receiver freed a slot and woke us */
    }
    return r;
}

int ipc_recv(struct ipc_channel *ch, void *buf, uint32_t maxlen)
{
    if (ch == NULL || buf == NULL || ch->sched == NULL) {
        return IPC_ERR_INVAL;
    }

    /*
     * Block while the buffer is empty — F-E's headline behavior. `while`, not
     * `if`, for the same re-check-on-wake discipline as ipc_send() above.
     * Cooperative wait; see ipc_send()'s note (including the v0.8 SMP one).
     */
    int r;
    while ((r = ipc_try_recv_or_park(ch, buf, maxlen, get_cpu_local()->current))
                == IPC_ERR_WOULDBLOCK) {
        if (get_cpu_local()->current == NULL) {
            break;
        }
        scheduler_block(ch->sched);
        /* resumes here once a sender enqueued a message and woke us */
    }
    return r;
}
