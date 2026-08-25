/*
 * kernel/ipc/channel.h
 *
 * v0.4 F-E: the first inter-process communication primitive — a blocking,
 * bounded, fixed-message-size channel. This is the piece that finally makes a
 * "process" (process.h) more than a bookkeeping grouping: a thread owned by one
 * process can now hand a message to a thread owned by a DIFFERENT process, and
 * block until there's something to receive (or room to send).
 *
 * Semantics (a classic bounded producer/consumer buffer):
 *   - ipc_recv() on an EMPTY channel BLOCKS the calling thread (via
 *     scheduler_block(), scheduler.h) until a sender enqueues a message. This
 *     blocking-on-empty behavior is F-E's headline: it is the ONLY reason the
 *     receiver in the self-test ever leaves the CPU, so an interleaving that
 *     shows the sender running *between* the receiver's call and its return is
 *     unfakeable proof the block/wake path really fired.
 *   - ipc_send() on a FULL channel (IPC_QUEUE_CAP buffered messages) BLOCKS the
 *     calling thread until a receiver frees a slot. A bounded buffer that
 *     silently dropped or errored on full would be less correct, not more
 *     lightweight — so both directions genuinely block, symmetrically.
 *
 * SINGLE-WAITER by design (v0.4 scope, documented honestly per rule 8): a
 * channel tracks at most ONE blocked receiver and ONE blocked sender at a time
 * (the two waiting_* slots below). One sender + one receiver is exactly the
 * A -> B shape F-E must prove; N-waiter wait queues are a deliberate later
 * concern, not silently pretended-at here.
 *
 * ZERO hardware dependency BY DESIGN — no serial.h, no inline asm, no PMM
 * calls, exactly like thread.h/scheduler.h. It reaches the CPU only indirectly,
 * through scheduler_block()/scheduler_unblock(), which are themselves the pure
 * scheduling half over the (host-twinned) context_switch(). That is what lets
 * the whole ring-buffer + block/wake decision logic be host-unit-tested against
 * the real production code (tests/kernel/test_ipc.c), while the live cross-
 * process delivery is separately QEMU-proven (ipc_selftest()).
 *
 * Distinct file stem (channel) from ipc_selftest.c on purpose, and neither has
 * an .asm twin (ADR-0011 is satisfied trivially).
 */

#ifndef BUDDY_IPC_CHANNEL_H
#define BUDDY_IPC_CHANNEL_H

#include <stdint.h>

struct scheduler; /* forward-declared — see scheduler.h; keeps this header hardware-free */
struct thread;    /* forward-declared — see thread.h */

/*
 * Fixed message size and queue depth. Both are small on purpose (rule 5,
 * lightweight): a message is a fixed 64-byte buffer + a length, and the channel
 * buffers at most IPC_QUEUE_CAP of them before a sender has to wait. Fixed sizes
 * mean the whole channel is one flat, statically-sized struct with no dynamic
 * allocation — a sender never has to allocate and a receiver never has to free.
 */
#define IPC_MSG_MAX    64u  /* maximum payload bytes per message */
#define IPC_QUEUE_CAP   4u  /* messages buffered before a sender blocks */

/*
 * Return codes. ipc_send()/ipc_recv() return the non-negative number of payload
 * bytes transferred on success, or a negative code below on error. (ipc_recv()
 * has no error path in normal operation — it blocks until a message exists — so
 * it only ever returns a byte count.)
 */
#define IPC_ERR_TOOBIG (-1) /* ipc_send(): len > IPC_MSG_MAX (message too large) */
#define IPC_ERR_INVAL  (-2) /* NULL channel/buffer, or a NULL scheduler binding */

struct ipc_message {
    uint8_t  data[IPC_MSG_MAX];
    uint32_t len; /* valid payload bytes in data[] (0 .. IPC_MSG_MAX) */
};

/*
 * The channel itself: a fixed-capacity ring buffer of fixed-size messages plus
 * the single blocked-sender / blocked-receiver bookkeeping. `sched` binds the
 * channel to the scheduler whose current thread ipc_send()/ipc_recv() will block
 * (they always block the CALLING thread, i.e. sched->current).
 */
struct ipc_channel {
    struct ipc_message slots[IPC_QUEUE_CAP];
    uint32_t head;  /* index of the oldest buffered message (dequeue point) */
    uint32_t count; /* number of buffered messages, 0 .. IPC_QUEUE_CAP */

    struct scheduler *sched;

    /* At most one of each may be non-NULL at a time (single-waiter, see the
     * file header). waiting_receiver is set while a thread is blocked inside
     * ipc_recv() on an empty channel; waiting_sender while a thread is blocked
     * inside ipc_send() on a full channel. The counterparty clears the slot and
     * unblocks the waiter. */
    struct thread *waiting_receiver;
    struct thread *waiting_sender;
};

/*
 * Initializes an empty channel bound to scheduler `s`. `s` is where the calling
 * thread of a later send/recv is found (s->current) and blocked/woken.
 */
void ipc_channel_init(struct ipc_channel *ch, struct scheduler *s);

/*
 * Enqueue a message. Copies up to `len` bytes (len must be <= IPC_MSG_MAX) out
 * of `buf` into the channel. If the channel is full, BLOCKS the calling thread
 * until a receiver frees a slot, then completes. If a receiver is currently
 * blocked waiting for a message, wakes it (marks it ready — does NOT switch to
 * it; the current thread keeps running until it next blocks/yields/exits).
 * Returns the number of bytes enqueued (== len) on success, or a negative
 * IPC_ERR_* code.
 */
int ipc_send(struct ipc_channel *ch, const void *buf, uint32_t len);

/*
 * Dequeue the oldest message into `buf`, copying at most `maxlen` bytes (a
 * longer message is truncated to maxlen; the return value reflects what was
 * actually copied). If the channel is empty, BLOCKS the calling thread until a
 * sender enqueues a message. If a sender is currently blocked waiting for room,
 * wakes it. Returns the number of bytes copied into `buf` (>= 0), or a negative
 * IPC_ERR_* code on a bad argument.
 */
int ipc_recv(struct ipc_channel *ch, void *buf, uint32_t maxlen);

/*
 * v0.4 F-E runtime acceptance self-test (defined in ipc_selftest.c, not here,
 * so this pure-logic header stays hardware-free). Boots two threads in two
 * DIFFERENT processes over the cooperative context_switch mechanism, with
 * interrupts masked, and proves a message crosses the process boundary through
 * a genuine block-then-wake. Emits serial evidence. Not host-testable (it is
 * privileged/serial orchestration) — the pure channel logic it rests on is what
 * tests/kernel/test_ipc.c covers instead.
 */
void ipc_selftest(void);

#endif /* BUDDY_IPC_CHANNEL_H */
