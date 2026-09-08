/*
 * tests/kernel/test_ai_frame.c
 *
 * v0.8 Phase 7. Host proof of the kernel-side AI bridge framer
 * (kernel/drivers/ai_frame.c) — the code that turns a serial byte stream into
 * whole frames, and the only AI-path code inside the kernel.
 *
 * What it proves:
 *   1. Its constants equal the schema's. The kernel does not include a userspace
 *      header, so this test includes BOTH and fails if they drift.
 *   2. A real ai_encode()'d frame is reassembled byte-for-byte, including when
 *      delivered one byte at a time interleaved with nothing else.
 *   3. Resync: leading garbage, a truncated frame followed by a good one, and
 *      the "SSUTA" case where the discarded byte is itself a magic byte.
 *   4. An out-of-range body_len is refused WITHOUT the framer trusting it (it
 *      does not skip that many bytes — it goes back to hunting magic), so a
 *      hostile length cannot desynchronise the stream indefinitely.
 *   5. It never writes past its buffer: built with ASan/UBSan, and driven with a
 *      maximal-length frame plus a body_len of 0xFFFFFFFF.
 *
 * Build/run (Makefile `test` target):
 *   gcc -Wall -Wextra -DHOST_TEST -fsanitize=address,undefined -Ikernel/include \
 *       -o build/test_ai_frame tests/kernel/test_ai_frame.c \
 *       kernel/drivers/ai_frame.c user/ai_ast.c
 */

#include <stdio.h>
#include <stdint.h>
#include "../../kernel/drivers/ai_frame.h"
#include "../../user/ai_ast.h"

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

static ai_framer_t g_f;

/* Feed a byte run; return how many complete frames it produced. The last
 * completed frame is left in g_f for inspection. */
static uint32_t feed(const uint8_t *p, uint32_t n, uint32_t *last_len)
{
    uint32_t frames = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (ai_framer_feed(&g_f, p[i]) == AIF_FRAME) {
            frames++;
            if (last_len) { *last_len = ai_framer_len(&g_f); }
        }
    }
    return frames;
}

static int same(const uint8_t *a, const uint8_t *b, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) { if (a[i] != b[i]) { return 0; } }
    return 1;
}

int main(void)
{
    /* -------- 1. the kernel's constants ARE the schema's ------------------ */
    CHECK(AIF_FRAME_MAX == AI_FRAME_MAX, "constants: frame max matches the schema");
    CHECK(AIF_HDR_SIZE  == AI_HDR_SIZE,  "constants: header size matches the schema");
    CHECK(AIF_BODY_MAX  == AI_BODY_MAX,  "constants: body max matches the schema");
    CHECK(AIF_LEN_OFF   == 12u,          "constants: body_len is at offset 12");

    /* -------- 2. a real frame survives the round trip --------------------- */
    static uint8_t good[AI_FRAME_MAX];
    uint32_t glen;
    {
        ai_arg_t a[2];
        ai_arg_set_str(&a[0], AI_T_PATH, "/AI_OUT.TXT");
        ai_arg_set_str(&a[1], AI_T_STR,  "hi");
        glen = ai_encode(AI_KIND_ACTION, 42u, 2u, a, 2, good, sizeof(good));
        CHECK(glen > AI_HDR_SIZE, "fixture: a real encoded frame");
        CHECK(good[0] == 'S' && good[1] == 'U' && good[2] == 'T' && good[3] == 'A',
              "fixture: the magic the framer hunts is the schema's magic");
    }
    ai_framer_reset(&g_f);
    {
        uint32_t len = 0;
        CHECK(feed(good, glen, &len) == 1u, "framer: one frame in, one frame out");
        CHECK(len == glen, "framer: reported length is the encoded length");
        CHECK(same(g_f.buf, good, glen), "framer: reassembled byte-for-byte");
        ai_ast_t ast;
        CHECK(ai_decode(g_f.buf, len, &ast) == AI_REJ_OK && ast.seq == 42u,
              "framer: the reassembled frame still decodes (end-to-end)");
    }
    {   /* back-to-back frames, no gap: the second must not be swallowed */
        uint32_t len = 0;
        ai_framer_reset(&g_f);
        uint32_t n1 = feed(good, glen, &len);
        uint32_t n2 = feed(good, glen, &len);
        CHECK(n1 == 1u && n2 == 1u && len == glen,
              "framer: back-to-back frames are both delivered");
    }

    /* -------- 3. resync ---------------------------------------------------- */
    {
        static const uint8_t junk[] = { 'h','i',' ','t','h','e','r','e',0x00,0xFF,0x7F };
        uint32_t len = 0;
        ai_framer_reset(&g_f);
        g_f.dropped = 0;
        CHECK(feed(junk, sizeof(junk), &len) == 0u, "resync: garbage yields no frame");
        CHECK(feed(good, glen, &len) == 1u && len == glen && same(g_f.buf, good, glen),
              "resync: a frame after garbage is delivered intact");
        CHECK(g_f.dropped == sizeof(junk), "resync: every discarded byte is counted");
    }
    {   /* the partial-match case: a discarded byte that is itself magic[0] */
        static const uint8_t s1[] = { 'S' };
        static const uint8_t s2[] = { 'S', 'U' };
        uint32_t len = 0;
        ai_framer_reset(&g_f);
        feed(s1, 1, 0);
        CHECK(feed(good, glen, &len) == 1u && same(g_f.buf, good, glen),
              "resync: \"S\" + frame — the restart byte is not lost");
        ai_framer_reset(&g_f);
        feed(s2, 2, 0);
        CHECK(feed(good, glen, &len) == 1u && same(g_f.buf, good, glen),
              "resync: \"SU\" + frame — a 2-byte partial match restarts correctly");
    }
    {   /* A truncated frame corrupts the frame that follows it — that is the
         * nature of a byte stream. The guarantee is that corruption is CAUGHT
         * (CRC, in ring 3) and that the stream recovers at the next magic. */
        uint32_t len = 0;
        ai_ast_t ast;
        ai_framer_reset(&g_f);
        feed(good, glen - 2u, 0);                       /* truncated */
        CHECK(feed(good, glen, &len) == 1u, "truncation: a frame is still emitted");
        CHECK(ai_decode(g_f.buf, len, &ast) != AI_REJ_OK,
              "truncation: the corrupt frame is rejected by the decoder, not run");
        /* The driver resets after taking a frame, which is also what discards the
         * unusable tail of the frame the truncation ate into. */
        ai_framer_reset(&g_f);
        CHECK(feed(good, glen, &len) == 1u && same(g_f.buf, good, glen),
              "truncation: the stream recovers on the next frame");
    }

    /* -------- 4. a hostile length is refused, not obeyed ------------------- */
    {
        static uint8_t hdr[AIF_HDR_SIZE];
        uint32_t len = 0;
        for (uint32_t i = 0; i < AIF_HDR_SIZE; i++) { hdr[i] = 0; }
        hdr[0] = 'S'; hdr[1] = 'U'; hdr[2] = 'T'; hdr[3] = 'A';
        hdr[AIF_LEN_OFF] = 0xFF; hdr[AIF_LEN_OFF + 1] = 0xFF;
        hdr[AIF_LEN_OFF + 2] = 0xFF; hdr[AIF_LEN_OFF + 3] = 0xFF;

        ai_framer_reset(&g_f);
        CHECK(feed(hdr, AIF_HDR_SIZE, &len) == 0u,
              "hostile length: 0xFFFFFFFF body_len yields no frame");
        CHECK(g_f.need == 0u && g_f.got == 0u,
              "hostile length: the framer went back to hunting, it did not skip 4 GiB");
        CHECK(feed(good, glen, &len) == 1u && same(g_f.buf, good, glen),
              "hostile length: the very next real frame is delivered");

        /* one byte over the maximum is the boundary that matters */
        uint32_t over = AIF_BODY_MAX + 1u;
        hdr[AIF_LEN_OFF]     = (uint8_t)over;
        hdr[AIF_LEN_OFF + 1] = (uint8_t)(over >> 8);
        hdr[AIF_LEN_OFF + 2] = (uint8_t)(over >> 16);
        hdr[AIF_LEN_OFF + 3] = (uint8_t)(over >> 24);
        ai_framer_reset(&g_f);
        CHECK(feed(hdr, AIF_HDR_SIZE, &len) == 0u && g_f.need == 0u,
              "hostile length: AI_BODY_MAX + 1 refused");
    }
    {   /* exactly the maximum: must be accepted, and must not write past buf */
        static uint8_t big[AIF_FRAME_MAX];
        uint32_t len = 0;
        for (uint32_t i = 0; i < AIF_FRAME_MAX; i++) { big[i] = (uint8_t)(i & 0xFF); }
        big[0] = 'S'; big[1] = 'U'; big[2] = 'T'; big[3] = 'A';
        big[AIF_LEN_OFF]     = (uint8_t)AIF_BODY_MAX;
        big[AIF_LEN_OFF + 1] = (uint8_t)(AIF_BODY_MAX >> 8);
        big[AIF_LEN_OFF + 2] = 0;
        big[AIF_LEN_OFF + 3] = 0;
        ai_framer_reset(&g_f);
        CHECK(feed(big, AIF_FRAME_MAX, &len) == 1u && len == AIF_FRAME_MAX,
              "boundary: a maximum-size frame is framed exactly");
        CHECK(same(g_f.buf, big, AIF_FRAME_MAX),
              "boundary: maximum-size frame content intact (ASan proves no overrun)");
    }
    {   /* an empty body is framed; validity is the decoder's call, not ours */
        static uint8_t empty[AIF_HDR_SIZE];
        uint32_t len = 0;
        ai_ast_t ast;
        for (uint32_t i = 0; i < AIF_HDR_SIZE; i++) { empty[i] = 0; }
        empty[0] = 'S'; empty[1] = 'U'; empty[2] = 'T'; empty[3] = 'A';
        empty[4] = (uint8_t)AI_SCHEMA_VER;   /* otherwise valid, so the rejection */
        empty[6] = (uint8_t)AI_KIND_ACTION;  /* below is about the LENGTH alone   */
        ai_framer_reset(&g_f);
        CHECK(feed(empty, AIF_HDR_SIZE, &len) == 1u && len == AIF_HDR_SIZE,
              "boundary: body_len 0 is framed (the kernel does not judge validity)");
        CHECK(ai_decode(g_f.buf, len, &ast) == AI_REJ_LENGTH,
              "boundary: ring 3 is what rejects it, with AI_REJ_LENGTH");
    }
    CHECK(ai_framer_feed(0, 'S') == AIF_RESYNC, "NULL framer does not crash");
    CHECK(ai_framer_len(0) == 0u, "NULL framer reports no frame");

    printf("\n%d checks, %d failed\n", tests_run, tests_failed);
    if (tests_failed == 0) {
        printf("test_ai_frame: ALL PASS\n");
        return 0;
    }
    return 1;
}
