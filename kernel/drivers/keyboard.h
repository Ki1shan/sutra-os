/*
 * kernel/drivers/keyboard.h — v0.5 G-B PS/2 keyboard driver.
 *
 * First real hardware device IRQ this kernel unmasks (IRQ1). The driver splits,
 * as this project does everywhere, into pure hardware-independent logic and the
 * privileged mechanism:
 *
 *   - PURE (host-tested in tests/kernel/test_keyboard.c):
 *       * scancode-set-1 -> ASCII translation with shift state
 *         (keyboard_decode_scancode / keyboard_update_shift, defined in
 *         keyboard_decode.c — no port I/O, compiled into BOTH the kernel and
 *         the host test);
 *       * the single-producer/single-consumer ring buffer (the inline helpers
 *         below — index arithmetic only).
 *   - MECHANISM (QEMU-proven, keyboard.c): the __attribute__((interrupt)) IRQ1
 *     handler that reads port 0x60, feeds the pure logic, and EOIs the PIC; plus
 *     keyboard_init() (installs the gate via idt_install_irq_handler(), then
 *     unmasks IRQ1) and the non-blocking keyboard_poll_char().
 *
 * A scheduler-blocking read (a thread that sleeps until a key arrives) is
 * deliberately deferred to the v0.6 shell — G-B provides only the non-blocking
 * poll, which is all the echo acceptance test and a future cooperative reader
 * need.
 */

#ifndef BUDDY_KEYBOARD_H
#define BUDDY_KEYBOARD_H

#include <stdint.h>

/*
 * Pure scancode-set-1 MAKE-code -> ASCII translation. `shift` is nonzero when a
 * shift key is currently held. Returns 0 for any code that does not produce a
 * character (modifiers, unmapped keys). `make` is expected to be a make code
 * (0x00-0x7F); callers strip break codes (bit 7) before calling. Defined in
 * keyboard_decode.c — hardware-independent, host-tested.
 */
char keyboard_decode_scancode(uint8_t make, uint32_t modifiers);

/*
 * Pure shift-state transition: given the current shift-held flag and a raw
 * scancode (make OR break), return the new shift-held flag. Left/right shift
 * make (0x2A/0x36) -> held; their break codes (0xAA/0xB6) -> released;
 * everything else leaves the state unchanged. Host-tested.
 */
uint32_t keyboard_update_shift(uint32_t modifiers, uint8_t scancode);

/*
 * Single-producer (the IRQ1 handler) / single-consumer (keyboard_poll_char())
 * byte ring. head is written only by the producer, tail only by the consumer;
 * each side only reads the other's index. On this uniprocessor kernel the
 * handler runs behind a DPL-0 interrupt gate (IF=0), so it completes atomically
 * with respect to the consumer — no lock, and no memory barrier, is needed (the
 * two never truly run concurrently; they only interleave on one core). head/tail
 * are volatile so the poll loop re-reads them rather than caching across the
 * loop. One slot is left empty to distinguish full from empty.
 */
#define KBD_RING_SIZE 128

struct kbd_ring {
    volatile uint32_t head;
    volatile uint32_t tail;
    char buf[KBD_RING_SIZE];
};

/* Producer: append c. Returns 1 if stored, 0 if the ring was full (byte dropped). */
static inline int kbd_ring_push(struct kbd_ring *r, char c)
{
    uint32_t next = (r->head + 1u) % KBD_RING_SIZE;
    if (next == r->tail) {
        return 0; /* full — drop the newest byte rather than clobber the oldest */
    }
    r->buf[r->head] = c;
    r->head = next;
    return 1;
}

/* Consumer: pop the oldest byte into *out. Returns 1 if one was available, else 0. */
static inline int kbd_ring_pop(struct kbd_ring *r, char *out)
{
    if (r->head == r->tail) {
        return 0; /* empty */
    }
    *out = r->buf[r->tail];
    r->tail = (r->tail + 1u) % KBD_RING_SIZE;
    return 1;
}

/*
 * Install the IRQ1 handler and unmask the line. MUST be called with interrupts
 * globally masked (IF=0): it installs the gate and unmasks the PIC line before
 * any keyboard interrupt can be delivered, so there is no window in which an
 * IRQ1 could hit a not-yet-installed gate (pic.h's standing safety rule).
 */
void keyboard_init(void);

/*
 * Non-blocking: returns the next buffered character (0-255), or -1 if none is
 * available. Safe to call with interrupts enabled — it is the single consumer of
 * the ring the IRQ1 handler produces into.
 */
int keyboard_poll_char(void);

/*
 * Drains the ring and echoes each character to serial. Call from the BSP ONLY
 * (smp.c idle_loop() is the one caller) — see keyboard.c for why the ring's
 * lock-free single-consumer contract depends on that.
 */
void keyboard_drain_echo(void);

#endif /* BUDDY_KEYBOARD_H */
