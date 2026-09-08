/*
 * kernel/drivers/ai_frame.c — see ai_frame.h.
 *
 * One byte at a time, no lookahead, no buffering beyond the frame being built.
 * The invariant that matters: nothing is ever written past buf[AIF_FRAME_MAX-1],
 * because `need` is only ever set to AIF_HDR_SIZE + body_len AFTER body_len has
 * been checked against AIF_BODY_MAX, and a byte is stored only while
 * got < need <= AIF_FRAME_MAX.
 */

#include "ai_frame.h"

static const uint8_t g_magic[4] = { 'S', 'U', 'T', 'A' };

void ai_framer_reset(ai_framer_t *f)
{
    if (!f) { return; }
    f->got  = 0;
    f->need = 0;
}

uint32_t ai_framer_len(const ai_framer_t *f)
{
    if (!f || f->need == 0u || f->got < f->need) { return 0; }
    return f->need;
}

int ai_framer_feed(ai_framer_t *f, uint8_t b)
{
    if (!f) { return AIF_RESYNC; }

    /* A frame was completed and not taken: start the next one cleanly rather
     * than appending to it. */
    if (f->need != 0u && f->got >= f->need) { ai_framer_reset(f); }

    /* --- hunting the magic ------------------------------------------------ */
    if (f->got < sizeof(g_magic)) {
        if (b == g_magic[f->got]) {
            f->buf[f->got++] = b;
            return AIF_NEED;
        }
        /* Mismatch. A byte that equals magic[0] may itself begin a frame — that
         * is the case "SSUTA" must not lose. Nothing else in the discarded
         * prefix can be a frame start: 'S' occurs only at index 0 of the magic,
         * so no partial match can overlap itself and the new byte is the only
         * possible restart point. */
        f->dropped += f->got + 1u;
        f->got = 0;
        if (b == g_magic[0]) {
            f->buf[f->got++] = b;
            f->dropped--;
        }
        return AIF_RESYNC;
    }

    /* --- header ----------------------------------------------------------- */
    if (f->got < AIF_HDR_SIZE) {
        f->buf[f->got++] = b;
        if (f->got == AIF_HDR_SIZE) {
            uint32_t blen = (uint32_t)f->buf[AIF_LEN_OFF] |
                            ((uint32_t)f->buf[AIF_LEN_OFF + 1u] << 8) |
                            ((uint32_t)f->buf[AIF_LEN_OFF + 2u] << 16) |
                            ((uint32_t)f->buf[AIF_LEN_OFF + 3u] << 24);
            if (blen > AIF_BODY_MAX) {
                /* Unframeable. Drop the header and hunt again — do NOT trust the
                 * length far enough to skip that many bytes. */
                f->dropped += AIF_HDR_SIZE;
                ai_framer_reset(f);
                return AIF_RESYNC;
            }
            /* body_len 0 or 1..3 is framed and handed up; the schema's "a body is
             * never shorter than 4" is a validity rule, and ai_decode() owns it. */
            f->need = AIF_HDR_SIZE + blen;
            if (f->got == f->need) { f->frames++; return AIF_FRAME; }
        }
        return AIF_NEED;
    }

    /* --- body ------------------------------------------------------------- */
    f->buf[f->got++] = b;
    if (f->got == f->need) { f->frames++; return AIF_FRAME; }
    return AIF_NEED;
}
