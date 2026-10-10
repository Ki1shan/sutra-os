/*
 * user/ai_ipc.h — guest-local AST transport between the desktop (INIT.ELF) and the
 * AI service (AI_SVC.ELF), layered over the kernel's 64-byte IPC messages.
 *
 * WHY THIS EXISTS. The AST frame the two processes already speak (ai_ast.h) is up
 * to AI_FRAME_MAX = 4096 bytes; a kernel IPC message is IPC_MSG_MAX = 64 bytes.
 * So a frame must be split into length-prefixed chunks, sent as separate IPC
 * messages, and reassembled on the far side into the same contiguous buffer that
 * ai_decode()/handle_frame() already expect. This header is that split/reassemble
 * protocol and nothing more — it carries an OPAQUE byte blob. It does NOT parse,
 * validate, or trust the frame: every security decision still happens where it
 * already does (ai_decode → ai_validate_action → the kernel capability gate). The
 * transport moving a frame is not the frame being authorized.
 *
 * TWO CHANNELS, one direction each, so a reply never races a request in the same
 * FIFO: CH_AI_REQ (desktop → service) and CH_AI_RES (service → desktop). Each
 * channel is single-sender / single-receiver here, so the kernel channel's FIFO
 * order == send order == chunk order, which is what lets the reassembler trust the
 * offset field to be monotonic.
 *
 * The pure functions (ai_ipc_chunk_count / ai_ipc_pack_chunk / ai_ipc_reasm_*)
 * touch no syscall and are unit-tested on the host (tests/kernel/test_ai_ipc.c).
 * The syscall wrappers (ai_ipc_send_frame / ai_ipc_poll_frame) are the only part
 * that talks to the kernel, kept thin so the testable logic is the interesting part.
 *
 * ponytail: userspace busy-retry on a full channel, no wait-queue — matches the
 * service's existing rdtsc pacing. Upgrade path = the same real sleep/wakeup that
 * ai_service.c's IDLE PACING comment already names.
 */
#ifndef SUTRA_AI_IPC_H
#define SUTRA_AI_IPC_H

#include <stdint.h>

/* Channel IDs — indices into the kernel's g_channels[MAX_CHANNELS=16] table. Two
 * dedicated slots; nothing else in the system uses these numbers. */
#define CH_AI_REQ  4u   /* desktop -> AI service: a free-text REQUEST frame */
#define CH_AI_RES  5u   /* AI service -> desktop: a RESULT/ERROR frame      */

/* Non-blocking IPC syscalls (kernel syscall.c cases 44/45). Return >0 bytes moved,
 * 0 (send only, never for recv), or a negative IPC_ERR_* — notably -3 WOULDBLOCK. */
#define SC_IPC_TRY_SEND 44u
#define SC_IPC_TRY_RECV 45u
#define AI_IPC_WOULDBLOCK (-3)

/* Wire format of ONE 64-byte IPC message. 4-byte header + up to 60 payload bytes.
 * total = full frame length (bytes); off = byte offset of this chunk's payload
 * within the frame. A frame is complete when a chunk with off + payload_len == total
 * has been received. Little-endian, but only ever read/written by this header on
 * one machine, so endianness is moot. */
#define AI_IPC_HDR   4u
#define AI_IPC_PAYLOAD (64u - AI_IPC_HDR)   /* 60 */
#define AI_IPC_FRAME_MAX 4096u              /* == AI_FRAME_MAX; the reassembly ceiling */

/* Chunks needed to carry a frame of `n` bytes (n>0). */
static inline uint32_t ai_ipc_chunk_count(uint32_t n) {
    return (n + AI_IPC_PAYLOAD - 1u) / AI_IPC_PAYLOAD;
}

/* Pack chunk index `i` of frame [src, n) into the 64-byte `msg`. Returns the total
 * message length (header + payload) to hand sys_ipc_try_send, or 0 if i is out of
 * range for this frame. */
static inline uint32_t ai_ipc_pack_chunk(const uint8_t *src, uint32_t n,
                                         uint32_t i, uint8_t *msg) {
    uint32_t off = i * AI_IPC_PAYLOAD;
    if (n == 0u || off >= n) { return 0u; }
    uint32_t take = n - off;
    if (take > AI_IPC_PAYLOAD) { take = AI_IPC_PAYLOAD; }
    msg[0] = (uint8_t)(n & 0xFFu);
    msg[1] = (uint8_t)((n >> 8) & 0xFFu);
    msg[2] = (uint8_t)(off & 0xFFu);
    msg[3] = (uint8_t)((off >> 8) & 0xFFu);
    for (uint32_t k = 0; k < take; k++) { msg[AI_IPC_HDR + k] = src[off + k]; }
    return AI_IPC_HDR + take;
}

/* Reassembly state. Caller owns one per receive channel across poll calls. */
typedef struct {
    uint8_t  buf[AI_IPC_FRAME_MAX];
    uint32_t total;   /* declared frame length, 0 until the first chunk arrives */
    uint32_t got;     /* contiguous bytes received so far                       */
} ai_ipc_reasm_t;

static inline void ai_ipc_reasm_init(ai_ipc_reasm_t *r) { r->total = 0u; r->got = 0u; }

/* Feed one received IPC message (`msg`, `mlen` bytes) into the reassembler.
 * Returns:
 *   >0  a COMPLETE frame is now in r->buf; the value is its length. Caller must
 *       consume r->buf then call ai_ipc_reasm_init() before the next frame.
 *    0  chunk accepted, frame still incomplete.
 *   <0  protocol error (bad header, non-monotonic offset, overflow) — the caller
 *       should reset with ai_ipc_reasm_init() and drop the partial frame. A single
 *       untrusted producer cannot smuggle a frame past ai_decode() this way; the
 *       worst it does is corrupt its OWN frame, which ai_decode then rejects. */
static inline int32_t ai_ipc_reasm_push(ai_ipc_reasm_t *r,
                                        const uint8_t *msg, uint32_t mlen) {
    if (mlen < AI_IPC_HDR) { return -1; }
    uint32_t total = (uint32_t)msg[0] | ((uint32_t)msg[1] << 8);
    uint32_t off   = (uint32_t)msg[2] | ((uint32_t)msg[3] << 8);
    uint32_t take  = mlen - AI_IPC_HDR;
    if (total == 0u || total > AI_IPC_FRAME_MAX) { return -2; }
    /* First chunk of a frame declares the total; later chunks must agree, and each
     * chunk must land exactly where the previous one left off (FIFO order). */
    if (r->got == 0u) { r->total = total; }
    else if (total != r->total) { return -3; }
    if (off != r->got) { return -4; }
    if (off + take > total) { return -5; }
    for (uint32_t k = 0; k < take; k++) { r->buf[off + k] = msg[AI_IPC_HDR + k]; }
    r->got += take;
    if (r->got == r->total) { return (int32_t)r->total; }
    return 0;
}

#ifndef AI_IPC_NO_SYSCALLS
/* ---- syscall wrappers (guest only; excluded from the host unit test) ---------- */

static inline int64_t ai_ipc_sc_try_send(uint32_t ch, const uint8_t *buf, uint64_t len) {
    int64_t r;
    __asm__ volatile("int $0x80" : "=a"(r)
                     : "a"(SC_IPC_TRY_SEND), "D"((uint64_t)ch), "S"(buf), "d"(len)
                     : "memory");
    return r;
}
static inline int64_t ai_ipc_sc_try_recv(uint32_t ch, uint8_t *buf, uint64_t cap) {
    int64_t r;
    __asm__ volatile("int $0x80" : "=a"(r)
                     : "a"(SC_IPC_TRY_RECV), "D"((uint64_t)ch), "S"(buf), "d"(cap)
                     : "memory");
    return r;
}

/* Send a whole frame [buf, len) over `ch` as ordered chunks. Retries a full channel
 * a bounded number of times (the receiver drains it on its own loop, on another
 * CPU under SMP), then gives up rather than spin forever if the peer is dead.
 * Returns 1 if every chunk was sent, 0 otherwise. */
static inline int ai_ipc_send_frame(uint32_t ch, const uint8_t *buf, uint32_t len) {
    if (len == 0u || len > AI_IPC_FRAME_MAX) { return 0; }
    uint32_t chunks = ai_ipc_chunk_count(len);
    for (uint32_t i = 0; i < chunks; i++) {
        uint8_t msg[64];
        uint32_t mlen = ai_ipc_pack_chunk(buf, len, i, msg);
        if (mlen == 0u) { return 0; }
        /* ponytail: bounded busy-retry, no wait-queue. ~1M spins is plenty for the
         * peer to free a slot; exceeding it means the peer is not draining. */
        uint32_t tries = 0u;
        int64_t r;
        while ((r = ai_ipc_sc_try_send(ch, msg, mlen)) == AI_IPC_WOULDBLOCK) {
            if (++tries > 1000000u) { return 0; }
        }
        if (r != (int64_t)mlen) { return 0; }
    }
    return 1;
}

/* Non-blocking: pull at most one IPC message off `ch` into the reassembler. Returns
 * the same codes as ai_ipc_reasm_push (>0 = frame length ready in r->buf), or 0 if
 * the channel was empty this round. Never blocks — safe to call once per event-loop
 * iteration. */
static inline int32_t ai_ipc_poll_frame(uint32_t ch, ai_ipc_reasm_t *r) {
    uint8_t msg[64];
    int64_t got = ai_ipc_sc_try_recv(ch, msg, sizeof(msg));
    if (got == AI_IPC_WOULDBLOCK || got == 0) { return 0; }
    if (got < 0) { ai_ipc_reasm_init(r); return 0; }  /* bad channel id etc. */
    int32_t rc = ai_ipc_reasm_push(r, msg, (uint32_t)got);
    if (rc < 0) { ai_ipc_reasm_init(r); return 0; }   /* drop corrupt partial */
    return rc;
}
#endif /* AI_IPC_NO_SYSCALLS */

#endif /* SUTRA_AI_IPC_H */
