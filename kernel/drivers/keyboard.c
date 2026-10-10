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
#include "serial.h"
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

/* Current modifiers state, owned exclusively by the (serialized) IRQ handler. */
static uint32_t g_modifiers;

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

    g_modifiers = keyboard_update_shift(g_modifiers, scancode);

    if (!(scancode & 0x80)) { /* make code (a key press, not a release) */
        char c = keyboard_decode_scancode(scancode, g_modifiers);
        if (c) {
            kbd_ring_push(&g_kbd_ring, c); /* full ring drops the newest byte */
        }
        extern void push_gui_event(uint32_t type, uint32_t d1, uint32_t d2, uint32_t d3);
        push_gui_event(2, scancode, (uint32_t)c, g_modifiers);
    } else {
        extern void push_gui_event(uint32_t type, uint32_t d1, uint32_t d2, uint32_t d3);
        push_gui_event(2, scancode, 0, g_modifiers); // Release event
    }

    /* EOI both controllers. After SMP bring-up (ioapic_init + pic_disable) IRQ1
     * is delivered as LAPIC vector 33 and MUST be acknowledged via the LAPIC EOI
     * register: without it the LAPIC in-service bit for vector 33 stays set, the
     * processor priority is stuck at class 2, and vector 32 (the LAPIC timer,
     * same class) is never delivered again on the BSP — so the BSP alone never
     * preempts (IRQ1 routes only to APIC ID 0). lapic_eoi() is a no-op in pure
     * PIC boot (LAPIC MMIO unmapped) and pic_send_eoi(1) is harmless against a
     * disabled PIC, so this is correct in PIC, APIC, and the transitional mode. */
    extern void lapic_eoi(void);
    extern void pic_send_eoi(int);
    lapic_eoi();
    pic_send_eoi(1);
}

void keyboard_init(void)
{
    idt_install_irq_handler(KBD_IRQ, (void *)keyboard_isr);
    extern void ioapic_route_irq(uint8_t irq, uint8_t vector);
    extern int ioapic_active(void);
    ioapic_route_irq(1, 33);
    /* Enable IRQ1 on exactly ONE controller. In APIC mode (ioapic_init done,
     * PIC disabled) the IOAPIC route above delivers it; unmasking the PIC line
     * too would make the 8259 deliver the same edge a second time — every key
     * would decode twice. Only unmask the PIC in pure-PIC boot (no IOAPIC),
     * where ioapic_route_irq() was a no-op. Mirrors mouse_init. */
    if (!ioapic_active())
        pic_unmask_irq(1);
}

int keyboard_poll_char(void)
{
    char c;
    if (kbd_ring_pop(&g_kbd_ring, &c)) {
        return (int)(unsigned char)c;
    }
    return -1;
}

/*
 * v0.8 SMP: drain the ring and echo to serial. Lives here, in the ring's owner,
 * and is called from exactly ONE place — the BSP's idle thread (smp.c
 * idle_loop()).
 *
 * It used to be an inline loop in kernel_main() after its `sti`, which worked
 * only because pre-SMP there was no idle thread: with an empty ready queue the
 * timer had nothing to switch to, so it returned to kernel_main's stack after
 * every tick. v0.8 gives every CPU an idle thread, so the FIRST tick moves the
 * BSP off kernel_main's stack permanently and that loop stopped running -- the
 * keyboard driver kept decoding into the ring with nobody draining it.
 *
 * BSP-only is a correctness requirement, not a nicety: keyboard.h documents the
 * ring as single-producer/single-consumer with no lock, the producer being the
 * IRQ1 handler. ioapic_route_irq() leaves the redirection entry's destination
 * field 0 (physical mode, APIC ID 0), so IRQ1 is delivered only to the BSP --
 * running this on the BSP keeps producer and consumer on one CPU, which is what
 * makes the lock-free ring sound.
 * ponytail: if IRQ1 is ever redirected or balanced across CPUs, this needs a
 * lock (or a per-CPU ring) -- the routing above is the invariant holding it up.
 */
void keyboard_drain_echo(void)
{
    int ch;
    while ((ch = keyboard_poll_char()) >= 0) {
        if (ch == '\n' || ch == '\r') {
            serial_write("Enter received\n");
        } else if (ch >= 32 && ch <= 126) {
            char buf[2] = { (char)ch, '\0' };
            uint64_t f = serial_line_begin();
            serial_line_str("[kbd] got '");
            serial_line_str(buf);
            serial_line_str("' (code ");
            serial_line_dec64((uint64_t)ch);
            serial_line_str(")\n");
            serial_line_end(f);
        }
    }
}
