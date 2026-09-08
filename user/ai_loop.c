/*
 * user/ai_loop.c  ->  INIT.ELF for the Phase 7 step-4 AI-bridge QEMU test.
 *
 * The smallest ring-3 program that proves the AI transport is REAL: it encodes a
 * genuine schema frame with ai_encode(), hands it to the kernel with SYS_AI_SEND,
 * and waits for SYS_AI_RECV to hand back a frame that ai_decode() accepts. The
 * host end (tests/integration/v0.8_ai_test.py) is a plain socket echo that
 * deliberately prepends garbage before echoing, so the round trip also exercises
 * the kernel framer's resync on real UART bytes rather than only in the host unit
 * test.
 *
 * What a PASS here means, precisely: COM2 was detected, a frame crossed the ring
 * boundary in both directions, the framer found it inside a dirty byte stream, and
 * the CRC still matched. It does NOT mean a model ran — nothing here pretends to
 * do inference, and no canned "AI response" is produced. The model adapter is a
 * later step; this proves the pipe it will speak through.
 *
 * Runs as INIT.ELF, so its caps are the kernel-granted CAP_ALL (which now includes
 * CAP_AI). The bounds checks below are also checked here, in ring 3, against the
 * REAL kernel: an oversize or empty send must be refused by the dispatcher.
 *
 * Exit code carries the verdict: 77 = round trip verified, 33 = failed.
 */

#include <stdint.h>
#include "ai_ast.h"

#define VERDICT_OK    77
#define VERDICT_FAIL  33
#define TEST_SEQ      0xC0FFEEu
#define POLL_MAX      2000000u   /* yields, not seconds: bounded so a dead bridge
                                  * ends the test instead of hanging QEMU */

static inline int64_t sys_write(const char *msg, int len)
{
    int64_t ret;
    __asm__ volatile("int $0x80" : "=a"(ret) : "a"(1), "D"(1), "S"(msg), "d"(len) : "memory");
    return ret;
}

static inline int64_t sys_ai_send(const uint8_t *buf, uint64_t len)
{
    int64_t ret;
    __asm__ volatile("int $0x80" : "=a"(ret) : "a"(17), "D"(buf), "S"(len) : "memory");
    return ret;
}

static inline int64_t sys_ai_recv(uint8_t *buf, uint64_t cap)
{
    int64_t ret;
    __asm__ volatile("int $0x80" : "=a"(ret) : "a"(18), "D"(buf), "S"(cap) : "memory");
    return ret;
}

static inline void sys_yield(void)
{
    __asm__ volatile("int $0x80" : : "a"(16) : "memory");
}

static inline void sys_exit(int code)
{
    __asm__ volatile("int $0x80" : : "a"(60), "D"(code) : "memory");
}

static int slen(const char *s) { int n = 0; while (s[n]) { n++; } return n; }
static void print(const char *s) { (void)sys_write(s, slen(s)); }

/* Freestanding decimal, signed: there is no printf here. */
static void print_i64(int64_t v)
{
    char buf[24];
    int i = 23;
    int neg = (v < 0);
    uint64_t u = neg ? (uint64_t)(-v) : (uint64_t)v;
    buf[i--] = '\0';
    if (u == 0) { buf[i--] = '0'; }
    while (u > 0) { buf[i--] = (char)('0' + (u % 10u)); u /= 10u; }
    if (neg) { buf[i--] = '-'; }
    print(&buf[i + 1]);
}

static void report(const char *label, int64_t v)
{
    print(label);
    print_i64(v);
    print("\n");
}

void _start(void)
{
    static uint8_t tx[AI_FRAME_MAX];
    static uint8_t rx[AI_FRAME_MAX];
    static ai_ast_t ast;
    int ok = 1;

    print("[ai-loop] up (INIT, CAP_ALL incl. CAP_AI)\n");

    /* ---- 1. the kernel's argument bounds are real ------------------------
     * Before anything optimistic: a zero-length and an oversize send must be
     * refused by the dispatcher. If these SUCCEED, the length bound is not being
     * enforced, which is worth failing the test over even if the echo works. */
    int64_t r_zero = sys_ai_send(tx, 0);
    int64_t r_over = sys_ai_send(tx, AI_FRAME_MAX + 1u);
    report("[ai-loop] send len=0 -> ", r_zero);
    report("[ai-loop] send len=AI_FRAME_MAX+1 -> ", r_over);
    if (r_zero >= 0) { print("[ai-loop] BUG: a zero-length send was accepted\n"); ok = 0; }
    if (r_over >= 0) { print("[ai-loop] BUG: an oversize send was accepted\n"); ok = 0; }

    /* ---- 2. a real frame, built by the real encoder ---------------------- */
    uint32_t tlen = ai_encode(AI_KIND_HELLO, TEST_SEQ, 0u, 0, 0, tx, sizeof(tx));
    report("[ai-loop] encoded HELLO bytes=", (int64_t)tlen);
    if (tlen == 0u) {
        print("[ai-loop] AI-BRIDGE FAIL (encoder refused to build the frame)\n");
        sys_exit(VERDICT_FAIL);
    }

    int64_t sent = sys_ai_send(tx, tlen);
    report("[ai-loop] sys_ai_send -> ", sent);
    if (sent < 0) {
        /* -ENODEV (19) here means no COM2 was attached: a configuration failure of
         * the test, not a code failure — say which it is rather than "FAIL". */
        print(sent == -19 ? "[ai-loop] AI-BRIDGE FAIL (no COM2 attached: -ENODEV)\n"
                          : "[ai-loop] AI-BRIDGE FAIL (send error)\n");
        sys_exit(VERDICT_FAIL);
    }
    if ((uint32_t)sent != tlen) {
        print("[ai-loop] AI-BRIDGE FAIL (short write reported)\n");
        sys_exit(VERDICT_FAIL);
    }

    /* ---- 3. wait for the echo ------------------------------------------- */
    int64_t got = 0;
    uint32_t polls = 0;
    for (polls = 0; polls < POLL_MAX; polls++) {
        got = sys_ai_recv(rx, sizeof(rx));
        if (got != 0) { break; }
        sys_yield();
    }
    report("[ai-loop] sys_ai_recv -> ", got);
    if (got <= 0) {
        print("[ai-loop] AI-BRIDGE FAIL (no frame came back)\n");
        sys_exit(VERDICT_FAIL);
    }

    /* ---- 4. it is the SAME frame, and it still validates ----------------- */
    if ((uint32_t)got != tlen) {
        print("[ai-loop] AI-BRIDGE FAIL (echoed length differs)\n");
        ok = 0;
    } else {
        for (uint32_t i = 0; i < tlen; i++) {
            if (rx[i] != tx[i]) {
                print("[ai-loop] AI-BRIDGE FAIL (echoed bytes differ)\n");
                ok = 0;
                break;
            }
        }
    }
    int rej = ai_decode(rx, (uint32_t)got, &ast);
    print("[ai-loop] ai_decode -> ");
    print(ai_rej_name(rej));
    print("\n");
    if (rej != AI_REJ_OK) { ok = 0; }
    else if (ast.kind != AI_KIND_HELLO || ast.seq != TEST_SEQ || ast.n_args != 0u) {
        print("[ai-loop] AI-BRIDGE FAIL (decoded frame is not the one sent)\n");
        ok = 0;
    }
    report("[ai-loop] decoded seq=", (int64_t)ast.seq);
    report("[ai-loop] polls until frame=", (int64_t)polls);

    if (ok) {
        print("[ai-loop] AI-BRIDGE OK (frame out, framed back in, CRC intact)\n");
        sys_exit(VERDICT_OK);
    }
    print("[ai-loop] AI-BRIDGE FAIL\n");
    sys_exit(VERDICT_FAIL);
    for (;;) { }
}
