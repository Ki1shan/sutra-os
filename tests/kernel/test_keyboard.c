/*
 * tests/kernel/test_keyboard.c — v0.5 G-B pure-logic host tests.
 *
 * Exercises the hardware-independent half of the PS/2 keyboard driver — the
 * scancode-set-1 -> ASCII table, the shift-state machine, and the SPSC ring
 * buffer — on the host, with NO port I/O. Links only keyboard_decode.c (which
 * itself touches no hardware); the ring helpers are header-inline. The privileged
 * mechanism (the IRQ1 handler reading port 0x60, the EOI, the gate install) is
 * proven only in real QEMU by the keyboard echo phase + QMP send-key harness —
 * never faked here (rule 3).
 *
 * The final block replays the EXACT raw scancode stream QEMU emits for the
 * injected sequence "Buddy5!" + Enter through the same update_shift/decode logic
 * the ISR uses, and asserts the decoded string — so this host test and the QEMU
 * integration test (tests/integration/keyboard_qmp_test.py) verify one behavior,
 * not two that can drift.
 */

#include "../../kernel/drivers/keyboard.h"
#include <stdio.h>
#include <string.h>

static int tests_run = 0;
static int tests_failed = 0;

#define CHECK(cond, msg) do {                         \
    tests_run++;                                      \
    if (!(cond)) {                                    \
        tests_failed++;                               \
        printf("FAIL: %s\n", msg);                    \
    }                                                 \
} while (0)

int main(void)
{
    /* --- decode: unshifted make codes --- */
    CHECK(keyboard_decode_scancode(0x1E, 0) == 'a', "0x1E -> 'a'");
    CHECK(keyboard_decode_scancode(0x30, 0) == 'b', "0x30 -> 'b'");
    CHECK(keyboard_decode_scancode(0x2C, 0) == 'z', "0x2C -> 'z'");
    CHECK(keyboard_decode_scancode(0x10, 0) == 'q', "0x10 -> 'q'");
    CHECK(keyboard_decode_scancode(0x19, 0) == 'p', "0x19 -> 'p'");
    CHECK(keyboard_decode_scancode(0x02, 0) == '1', "0x02 -> '1'");
    CHECK(keyboard_decode_scancode(0x0B, 0) == '0', "0x0B -> '0'");
    CHECK(keyboard_decode_scancode(0x39, 0) == ' ',  "0x39 -> space");
    CHECK(keyboard_decode_scancode(0x1C, 0) == '\n', "0x1C -> newline (Enter)");
    CHECK(keyboard_decode_scancode(0x0E, 0) == '\b', "0x0E -> backspace");
    CHECK(keyboard_decode_scancode(0x0F, 0) == '\t', "0x0F -> tab");
    CHECK(keyboard_decode_scancode(0x27, 0) == ';', "0x27 -> ';'");
    CHECK(keyboard_decode_scancode(0x35, 0) == '/', "0x35 -> '/'");

    /* --- decode: shifted make codes --- */
    CHECK(keyboard_decode_scancode(0x1E, 1) == 'A', "0x1E shift -> 'A'");
    CHECK(keyboard_decode_scancode(0x30, 1) == 'B', "0x30 shift -> 'B'");
    CHECK(keyboard_decode_scancode(0x2C, 1) == 'Z', "0x2C shift -> 'Z'");
    CHECK(keyboard_decode_scancode(0x02, 1) == '!', "0x02 shift -> '!'");
    CHECK(keyboard_decode_scancode(0x03, 1) == '@', "0x03 shift -> '@'");
    CHECK(keyboard_decode_scancode(0x04, 1) == '#', "0x04 shift -> '#'");
    CHECK(keyboard_decode_scancode(0x05, 1) == '$', "0x05 shift -> '$'");
    CHECK(keyboard_decode_scancode(0x06, 1) == '%', "0x06 shift -> '%'");
    CHECK(keyboard_decode_scancode(0x0B, 1) == ')', "0x0B shift -> ')'");
    CHECK(keyboard_decode_scancode(0x27, 1) == ':', "0x27 shift -> ':'");
    CHECK(keyboard_decode_scancode(0x35, 1) == '?', "0x35 shift -> '?'");
    CHECK(keyboard_decode_scancode(0x1A, 1) == '{', "0x1A shift -> '{'");
    CHECK(keyboard_decode_scancode(0x28, 1) == '"', "0x28 shift -> '\"'");
    CHECK(keyboard_decode_scancode(0x1C, 1) == '\n', "0x1C shift -> newline (Enter unchanged by shift)");
    CHECK(keyboard_decode_scancode(0x39, 1) == ' ',  "0x39 shift -> space (unchanged by shift)");

    /* --- decode: codes that must produce NO character --- */
    CHECK(keyboard_decode_scancode(0x00, 0) == 0, "0x00 -> none");
    CHECK(keyboard_decode_scancode(0x01, 0) == 0, "0x01 (Esc) -> none");
    CHECK(keyboard_decode_scancode(0x01, 1) == 0, "0x01 (Esc) shift -> none");
    CHECK(keyboard_decode_scancode(0x1D, 0) == 0, "0x1D (Ctrl) -> none");
    CHECK(keyboard_decode_scancode(0x2A, 0) == 0, "0x2A (LShift) -> none");
    CHECK(keyboard_decode_scancode(0x2A, 1) == 0, "0x2A (LShift) shift -> none");
    CHECK(keyboard_decode_scancode(0x3A, 0) == 0, "0x3A (Caps) -> none");
    CHECK(keyboard_decode_scancode(0x80, 0) == 0, "0x80 (>=128) -> none");
    CHECK(keyboard_decode_scancode(0xFF, 1) == 0, "0xFF (>=128) -> none");

    /* --- shift-state machine --- */
    CHECK(keyboard_update_shift(0, 0x2A) == 1, "LShift make -> held");
    CHECK(keyboard_update_shift(0, 0x36) == 1, "RShift make -> held");
    CHECK(keyboard_update_shift(1, 0xAA) == 0, "LShift break -> released");
    CHECK(keyboard_update_shift(1, 0xB6) == 0, "RShift break -> released");
    CHECK(keyboard_update_shift(1, 0x1E) == 1, "letter make leaves shift held");
    CHECK(keyboard_update_shift(0, 0x1E) == 0, "letter make leaves shift unheld");
    CHECK(keyboard_update_shift(1, 0x9E) == 1, "letter break leaves shift held");
    CHECK(keyboard_update_shift(0, 0xB0) == 0, "'b' break is not a shift release");

    /* --- SPSC ring buffer --- */
    {
        struct kbd_ring r = {0};
        char c;

        CHECK(kbd_ring_pop(&r, &c) == 0, "fresh ring is empty");

        CHECK(kbd_ring_push(&r, 'a') == 1, "push 'a'");
        CHECK(kbd_ring_push(&r, 'b') == 1, "push 'b'");
        CHECK(kbd_ring_push(&r, 'c') == 1, "push 'c'");
        CHECK(kbd_ring_pop(&r, &c) == 1 && c == 'a', "pop -> 'a' (FIFO)");
        CHECK(kbd_ring_pop(&r, &c) == 1 && c == 'b', "pop -> 'b'");
        CHECK(kbd_ring_pop(&r, &c) == 1 && c == 'c', "pop -> 'c'");
        CHECK(kbd_ring_pop(&r, &c) == 0, "ring empty again after draining");
    }
    {
        /* Capacity is KBD_RING_SIZE-1 (one slot reserved to tell full from empty). */
        struct kbd_ring r = {0};
        char c;
        int pushed = 0;
        for (int i = 0; i < KBD_RING_SIZE + 5; i++) {
            if (kbd_ring_push(&r, (char)('0' + (i % 10)))) {
                pushed++;
            }
        }
        CHECK(pushed == KBD_RING_SIZE - 1, "ring accepts exactly capacity (SIZE-1) before dropping");
        CHECK(kbd_ring_push(&r, 'x') == 0, "push on full ring is rejected (byte dropped)");

        int popped = 0;
        while (kbd_ring_pop(&r, &c)) {
            popped++;
        }
        CHECK(popped == KBD_RING_SIZE - 1, "drain returns exactly what was accepted");
    }
    {
        /* Wrap-around: interleave push/pop so head+tail cross the array end. */
        struct kbd_ring r = {0};
        char c;
        int ok = 1;
        for (int i = 0; i < KBD_RING_SIZE * 3; i++) {
            char expect = (char)('A' + (i % 26));
            if (!kbd_ring_push(&r, expect)) { ok = 0; break; }
            if (!kbd_ring_pop(&r, &c) || c != expect) { ok = 0; break; }
        }
        CHECK(ok, "push/pop wrap-around preserves values across the array boundary");
        CHECK(kbd_ring_pop(&r, &c) == 0, "ring empty after balanced wrap-around traffic");
    }

    /* --- end-to-end: the EXACT raw scancode stream QEMU emits for the injected
     * "Buddy5!" + Enter (shift-wrapped where the QMP send-key holds shift),
     * driven through the same update_shift + decode logic the ISR runs. This is
     * the host mirror of tests/integration/keyboard_qmp_test.py. --- */
    {
        static const unsigned char stream[] = {
            0x2A, 0x30, 0xB0, 0xAA, /* shift+b -> 'B' */
            0x16, 0x96,             /* u */
            0x20, 0xA0,             /* d */
            0x20, 0xA0,             /* d */
            0x15, 0x95,             /* y */
            0x06, 0x86,             /* 5 */
            0x2A, 0x02, 0x82, 0xAA, /* shift+1 -> '!' */
            0x1C, 0x9C,             /* Enter -> '\n' */
        };
        char out[32];
        int n = 0;
        int shift = 0;
        for (size_t i = 0; i < sizeof(stream); i++) {
            unsigned char sc = stream[i];
            shift = keyboard_update_shift(shift, sc);
            if (!(sc & 0x80)) {
                char ch = keyboard_decode_scancode(sc, shift);
                if (ch) {
                    out[n++] = ch;
                }
            }
        }
        out[n] = '\0';
        CHECK(strcmp(out, "Buddy5!\n") == 0, "injected scancode stream decodes to \"Buddy5!\\n\"");
        CHECK(shift == 0, "shift released at end of injected stream");
    }

    if (tests_failed == 0) {
        printf("test_keyboard: %d/%d checks passed\n", tests_run, tests_run);
        return 0;
    }
    printf("test_keyboard: %d/%d checks FAILED\n", tests_failed, tests_run);
    return 1;
}
