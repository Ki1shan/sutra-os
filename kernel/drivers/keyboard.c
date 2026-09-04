/*
 * kernel/drivers/keyboard.c — PS/2 keyboard mechanism (v0.5 G-B).
 *
 * The privileged, QEMU-proven half of the driver: the IRQ1 interrupt handler
 * (reads the scancode from the 8042 data port 0x60, runs it through the pure
 * translation in keyboard_decode.c, and pushes decoded characters into the ring
 * the poll consumer drains), plus keyboard_init() (installs the gate + unmasks
 * IRQ1) and keyboard_poll_char() (the non-blocking consumer). All the
 * hardware-independent logic — the scancode table, shift state, the ring
 * arithmetic — lives in keyboard.h/keyboard_decode.c and is host-tested; this
 * file is the part that can only be exercised on real (virtual) hardware.
 *
 * IRQ1 is the FIRST hardware device line this kernel unmasks beyond the timer.
 */

#include "keyboard.h"
#include "../arch/x86_64/cpu/io.h"
#include "../arch/x86_64/cpu/pic.h"
#include "../arch/x86_64/cpu/idt.h"
#include <stdint.h>

#define PS2_DATA_PORT 0x60 /* 8042 output buffer: the scancode byte */
#define KBD_IRQ       1

/*
 * GCC __attribute__((interrupt)) frame — mirrors the layout verified and
 * documented in idt.c (RIP/CS/RFLAGS/RSP/SS, all five pushed unconditionally in
 * long mode). The keyboard handler doesn't inspect it, but the attribute
 * requires the pointer parameter and the correct iretq epilogue depends on it.
 */
struct interrupt_frame {
    uint64_t ip;
    uint64_t cs;
    uint64_t flags;
    uint64_t sp;
    uint64_t ss;
};

/* The single ring shared between the IRQ1 producer and the poll consumer. */
static struct kbd_ring g_kbd_ring;

/* Current shift-held state, owned exclusively by the (serialized) IRQ handler. */
static int g_shift_held;

/*
 * IRQ1 handler. Runs behind a DPL-0 interrupt gate (IF=0), so it is atomic with
 * respect to keyboard_poll_char() on this uniprocessor — no lock needed. Reads
 * exactly one scancode per interrupt (QEMU's 8042 raises IRQ1 per byte),
 * threads it through the pure shift-state machine and decode table, buffers any
 * resulting character, and EOIs the PIC so the next key can be delivered.
 */
__attribute__((interrupt))
static void keyboard_isr(struct interrupt_frame *frame)
{
    (void)frame;

    uint8_t scancode = inb(PS2_DATA_PORT);

    g_shift_held = keyboard_update_shift(g_shift_held, scancode);

    if (!(scancode & 0x80)) { /* make code (a key press, not a release) */
        char c = keyboard_decode_scancode(scancode, g_shift_held);
        if (c) {
            kbd_ring_push(&g_kbd_ring, c); /* full ring drops the newest byte */
            extern void push_gui_event(uint32_t type, uint32_t d1, uint32_t d2, uint32_t d3);
            push_gui_event(2, scancode, (uint32_t)c, 0);
        }
    } else {
        extern void push_gui_event(uint32_t type, uint32_t d1, uint32_t d2, uint32_t d3);
        push_gui_event(2, scancode, 0, 0); // Release event
    }

    extern void lapic_eoi(void);
    lapic_eoi();
}

void keyboard_init(void)
{
    idt_install_irq_handler(KBD_IRQ, (void *)keyboard_isr);
    extern void ioapic_route_irq(uint8_t irq, uint8_t vector);
    ioapic_route_irq(1, 33);
}

int keyboard_poll_char(void)
{
    char c;
    if (kbd_ring_pop(&g_kbd_ring, &c)) {
        return (int)(unsigned char)c;
    }
    return -1;
}
