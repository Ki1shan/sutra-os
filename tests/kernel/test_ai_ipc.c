/*
 * tests/kernel/test_ai_ipc.c
 *
 * v0.8 desktop Pillar 3. Host-side proof of the chunked IPC transport that carries
 * an AST frame between the desktop (INIT.ELF) and the AI service (AI_SVC.ELF) over
 * the kernel's 64-byte IPC messages (user/ai_ipc.h).
 *
 * The transport is pure byte-moving — it must NOT alter, validate, or trust the
 * frame; ai_decode()/ai_validate_action() remain the security boundary. So the one
 * thing that matters here is byte-exactness: a frame split into <=64-byte chunks
 * and pushed through the reassembler in FIFO order comes back identical, for every
 * length from 1 byte up to the 4096-byte ceiling and across the 60-byte chunk
 * boundaries. Plus: malformed/out-of-order chunks are rejected, never silently
 * accepted (a corrupt partial must not masquerade as a good frame).
 *
 * AI_IPC_NO_SYSCALLS excludes the guest-only int-0x80 wrappers; only the pure
 * pack/reassemble logic is compiled here.
 *
 * Build/run (Makefile `test` target):
 *   gcc -Wall -Wextra -DAI_IPC_NO_SYSCALLS -fsanitize=address,undefined \
 *       -o build/test_ai_ipc tests/kernel/test_ai_ipc.c
 */
#ifndef AI_IPC_NO_SYSCALLS
#define AI_IPC_NO_SYSCALLS   /* the Makefile also passes -D; guard the double-define */
#endif
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "../../user/ai_ipc.h"

static int tests_run = 0;
static int tests_failed = 0;
#define CHECK(cond, msg) do { \
    tests_run++; \
    if (!(cond)) { tests_failed++; printf("FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); } \
    else { printf("PASS: %s\n", msg); } \
} while (0)

/* Split [src,n) into chunks and feed them, in order, through a fresh reassembler.
 * Returns 1 iff the reassembled bytes equal the input exactly. */
static int roundtrip(const uint8_t *src, uint32_t n) {
    ai_ipc_reasm_t r;
    ai_ipc_reasm_init(&r);
    uint32_t chunks = ai_ipc_chunk_count(n);
    int32_t completed = 0;
    for (uint32_t i = 0; i < chunks; i++) {
        uint8_t msg[64];
        uint32_t mlen = ai_ipc_pack_chunk(src, n, i, msg);
        if (mlen == 0u || mlen > 64u) { return 0; }
        int32_t rc = ai_ipc_reasm_push(&r, msg, mlen);
        if (i + 1u < chunks) {
            if (rc != 0) { return 0; }         /* not done yet */
        } else {
            if (rc != (int32_t)n) { return 0; } /* last chunk completes exactly */
            completed = 1;
        }
    }
    if (!completed) { return 0; }
    return memcmp(r.buf, src, n) == 0;
}

int main(void) {
    /* 1. Byte-exact round trip across every interesting length: boundaries around
     * the 60-byte payload, and the ceiling. Content is a position-dependent pattern
     * so a mis-placed chunk is caught, not masked by uniform bytes. */
    static uint8_t frame[AI_IPC_FRAME_MAX];
    for (uint32_t k = 0; k < AI_IPC_FRAME_MAX; k++) { frame[k] = (uint8_t)((k * 31u + 7u) & 0xFFu); }

    uint32_t lens[] = { 1, 2, 59, 60, 61, 119, 120, 121, 255, 256, 1000, 4095, 4096 };
    for (unsigned li = 0; li < sizeof(lens)/sizeof(lens[0]); li++) {
        char msg[64];
        snprintf(msg, sizeof msg, "roundtrip byte-exact len=%u", lens[li]);
        CHECK(roundtrip(frame, lens[li]), msg);
    }

    /* 2. chunk_count matches the ceiling division. */
    CHECK(ai_ipc_chunk_count(1) == 1, "chunk_count(1)==1");
    CHECK(ai_ipc_chunk_count(60) == 1, "chunk_count(60)==1");
    CHECK(ai_ipc_chunk_count(61) == 2, "chunk_count(61)==2");
    CHECK(ai_ipc_chunk_count(4096) == 69, "chunk_count(4096)==69"); /* 4096/60 -> 69 */

    /* 3. Out-of-order chunk is rejected (offset must equal bytes-so-far). Send
     * chunk 0 of a 2-chunk frame, then chunk 0 again instead of chunk 1. */
    {
        ai_ipc_reasm_t r; ai_ipc_reasm_init(&r);
        uint8_t m0[64], m1[64];
        (void)ai_ipc_pack_chunk(frame, 120, 0, m0);
        (void)ai_ipc_pack_chunk(frame, 120, 0, m1); /* wrong: offset 0 again */
        CHECK(ai_ipc_reasm_push(&r, m0, 64) == 0, "first chunk accepted, incomplete");
        CHECK(ai_ipc_reasm_push(&r, m1, 64) < 0, "duplicate/out-of-order chunk rejected");
    }

    /* 4. A chunk claiming a total over the ceiling is rejected outright. */
    {
        ai_ipc_reasm_t r; ai_ipc_reasm_init(&r);
        uint8_t m[64];
        uint32_t huge = AI_IPC_FRAME_MAX + 1u;
        m[0] = (uint8_t)(huge & 0xFF); m[1] = (uint8_t)((huge >> 8) & 0xFF);
        m[2] = 0; m[3] = 0;
        CHECK(ai_ipc_reasm_push(&r, m, 64) == -2, "oversized total rejected");
    }

    /* 5. A runt message shorter than the header is rejected. */
    {
        ai_ipc_reasm_t r; ai_ipc_reasm_init(&r);
        uint8_t m[2] = {0, 0};
        CHECK(ai_ipc_reasm_push(&r, m, 2) == -1, "sub-header message rejected");
    }

    /* 6. Two frames back-to-back through re-init: the reassembler is reusable and
     * carries no state between frames. */
    {
        CHECK(roundtrip(frame, 300) && roundtrip(frame + 1, 300),
              "reassembler reusable across frames");
    }

    printf("\n%d tests, %d failed\n", tests_run, tests_failed);
    return tests_failed ? 1 : 0;
}
