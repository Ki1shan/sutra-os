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
#include <stddef.h>
#include <stdint.h>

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

int ipc_send(struct ipc_channel *ch, const void *buf, uint32_t len)
{
    if (ch == NULL || buf == NULL || ch->sched == NULL) {
        return IPC_ERR_INVAL;
    }
    if (len > IPC_MSG_MAX) {
        return IPC_ERR_TOOBIG; /* fixed-size messages — refuse rather than truncate a SEND */
    }

    /*
     * Block while the buffer is full. A `while`, not an `if`, on purpose: when
     * scheduler_block() returns, this thread has been woken and rescheduled,
     * but it must RE-CHECK the condition rather than assume a slot is free —
     * the classic condition-variable discipline. (With the single-waiter model
     * a spurious wake can't actually happen, but coding it as a re-checked loop
     * is what keeps this correct if the waiter model is ever generalized, and
     * it costs nothing.)
     */
    while (ch->count == IPC_QUEUE_CAP) {
        ch->waiting_sender = ch->sched->current;
        scheduler_block(ch->sched);
        /* resumes here once a receiver freed a slot and woke us */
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
     * receiver. */
    if (ch->waiting_receiver != NULL) {
        struct thread *r = ch->waiting_receiver;
        ch->waiting_receiver = NULL;
        scheduler_unblock(ch->sched, r);
    }

    return (int)len;
}

int ipc_recv(struct ipc_channel *ch, void *buf, uint32_t maxlen)
{
    if (ch == NULL || buf == NULL || ch->sched == NULL) {
        return IPC_ERR_INVAL;
    }

    /*
     * Block while the buffer is empty — F-E's headline behavior. `while`, not
     * `if`, for the same re-check-on-wake discipline as ipc_send() above.
     */
    while (ch->count == 0) {
        ch->waiting_receiver = ch->sched->current;
        scheduler_block(ch->sched);
        /* resumes here once a sender enqueued a message and woke us */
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
     * (mark ready only; see the symmetric note in ipc_send()). */
    if (ch->waiting_sender != NULL) {
        struct thread *s = ch->waiting_sender;
        ch->waiting_sender = NULL;
        scheduler_unblock(ch->sched, s);
    }

    return (int)n;
}
