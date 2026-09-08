#ifndef BUDDY_AI_FRAME_H
#define BUDDY_AI_FRAME_H

/*
 * kernel/drivers/ai_frame.h — the AI bridge's byte-stream framer.
 *
 * A serial line delivers bytes, not messages. This is the smallest thing that
 * turns one into the other: find the magic, learn the length, collect the rest.
 *
 * It is deliberately the ONLY part of the AI path the kernel understands. The
 * kernel reads exactly two things from a frame — the 4-byte magic (to find where
 * a message starts) and the body length at offset 12 (to know where it ends) —
 * and nothing else. Kind, opcode, arguments and CRC are never examined here:
 * validating those is ring 3's job (user/ai_ast.c), so a compromised or buggy
 * model runtime cannot reach kernel parsing logic. Reading a length is not
 * trusting it: the length is bounds-checked before a single body byte is stored.
 *
 * Pure: only <stdint.h>, no I/O, no locks, no allocation, no kernel state — so
 * the resync/overrun behaviour is proven on the host (tests/kernel/
 * test_ai_frame.c) rather than debugged inside QEMU. Same discipline as
 * kernel/security/capability.c.
 *
 * The constants below MUST equal the schema's (ai/schema/sutra_ast_v1.md,
 * user/ai_ast.h). The kernel does not include a userspace header to get them;
 * test_ai_frame.c includes both and fails if they ever drift apart.
 */

#include <stdint.h>

#define AIF_FRAME_MAX  4096u
#define AIF_HDR_SIZE   20u
#define AIF_BODY_MAX   (AIF_FRAME_MAX - AIF_HDR_SIZE)
#define AIF_LEN_OFF    12u                  /* u32 LE body_len lives here */

/* ai_framer_feed() results. */
#define AIF_NEED       0                    /* byte consumed, frame incomplete  */
#define AIF_FRAME      1                    /* a whole frame is in f->buf       */
#define AIF_RESYNC     (-1)                 /* byte(s) discarded; hunting magic */

typedef struct {
    uint8_t  buf[AIF_FRAME_MAX];
    uint32_t got;        /* bytes accumulated so far                          */
    uint32_t need;       /* total frame size once the header is in, else 0    */
    uint32_t frames;     /* completed frames (diagnostics)                    */
    uint32_t dropped;    /* bytes discarded resyncing (diagnostics)           */
} ai_framer_t;

/* Discard any partial frame. Safe to call at any time; keeps the counters. */
void ai_framer_reset(ai_framer_t *f);

/* Feed one received byte. Returns AIF_NEED / AIF_FRAME / AIF_RESYNC. On
 * AIF_FRAME, the frame is f->buf[0 .. f->need-1]; call ai_framer_reset() once it
 * has been taken, or the next feed will be treated as a fresh frame anyway. */
int ai_framer_feed(ai_framer_t *f, uint8_t b);

/* Size of the completed frame in f->buf (0 unless the last feed returned
 * AIF_FRAME). */
uint32_t ai_framer_len(const ai_framer_t *f);

#endif /* BUDDY_AI_FRAME_H */
