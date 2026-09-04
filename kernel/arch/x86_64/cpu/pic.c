/*
 * kernel/arch/x86_64/cpu/pic.c
 *
 * See pic.h. Standard 8259 PIC remap sequence (ICW1-ICW4) — this is
 * fixed, well-documented PC hardware behavior, not something specific
 * to this project or requiring the same "verify against a moving spec"
 * caution the Limine protocol work needed (ADR-0002/ADR-0006). Same
 * confidence level as serial.c's UART init sequence.
 */

#include "pic.h"
#include "io.h"
#include <stdint.h>

#define PIC1_COMMAND 0x20
#define PIC1_DATA    0x21
#define PIC2_COMMAND 0xA0
#define PIC2_DATA    0xA1

#define PIC_EOI      0x20

#define ICW1_INIT    0x10
#define ICW1_ICW4    0x01
#define ICW4_8086    0x01

#define PIC1_VECTOR_OFFSET 0x20 /* IRQ0-7  -> vectors 32-39 */
#define PIC2_VECTOR_OFFSET 0x28 /* IRQ8-15 -> vectors 40-47 */

void pic_remap_and_mask(void)
{
    /* ICW1: begin initialization, expect ICW4 */
    outb(PIC1_COMMAND, ICW1_INIT | ICW1_ICW4);
    io_wait();
    outb(PIC2_COMMAND, ICW1_INIT | ICW1_ICW4);
    io_wait();

    /* ICW2: vector offsets */
    outb(PIC1_DATA, PIC1_VECTOR_OFFSET);
    io_wait();
    outb(PIC2_DATA, PIC2_VECTOR_OFFSET);
    io_wait();

    /* ICW3: PIC1<->PIC2 cascade wiring (fixed on real PC hardware: PIC2
     * is wired to PIC1's IRQ2 line) */
    outb(PIC1_DATA, 0x04); /* tell PIC1 that PIC2 is at its IRQ2 */
    io_wait();
    outb(PIC2_DATA, 0x02); /* tell PIC2 its own cascade identity */
    io_wait();

    /* ICW4: 8086 mode */
    outb(PIC1_DATA, ICW4_8086);
    io_wait();
    outb(PIC2_DATA, ICW4_8086);
    io_wait();

    /* Mask everything except IRQ0 (timer) on PIC1, mask everything on
     * PIC2 (v0.3 uses nothing above IRQ7). Mask bit = 1 means disabled;
     * 0xFE = 11111110 = only bit 0 (IRQ0) clear. */
    outb(PIC1_DATA, 0xFE);
    outb(PIC2_DATA, 0xFF);
}

void pic_send_eoi(int irq)
{
    if (irq >= 8) {
        outb(PIC2_COMMAND, PIC_EOI);
    }
    outb(PIC1_COMMAND, PIC_EOI);
}

/*
 * v0.5 G-A: per-line control of the 8259 interrupt-mask register (IMR), plus a
 * read-back accessor. v0.3 only ever wrote the whole IMR once (in
 * pic_remap_and_mask, leaving IRQ0 unmasked and everything else masked); real
 * device drivers need to enable their own line when they install a handler.
 *
 * STANDING SAFETY RULE (see pic.h): never unmask an IRQ that has no installed
 * IDT handler — an unmasked line with a zero gate faults on delivery. Callers
 * unmask only after installing their handler (G-B keyboard onward); G-A's
 * self-test unmasks+remasks purely to read the register back while interrupts
 * are still globally masked (IF=0), so nothing is actually delivered.
 *
 * The slave PIC (IRQ8-15) reaches the CPU only through the master's IRQ2
 * cascade, so unmasking any slave line must also clear the master's IRQ2 mask.
 */
void pic_unmask_irq(uint8_t irq)
{
    uint16_t port;
    uint8_t  bit;

    if (irq < 8) {
        port = PIC1_DATA;
        bit  = irq;
    } else {
        port = PIC2_DATA;
        bit  = (uint8_t)(irq - 8);

        uint8_t master = inb(PIC1_DATA);
        outb(PIC1_DATA, (uint8_t)(master & ~(1u << 2))); /* unmask cascade IRQ2 */
    }

    uint8_t mask = inb(port);
    outb(port, (uint8_t)(mask & ~(1u << bit)));
}

void pic_mask_irq(uint8_t irq)
{
    uint16_t port;
    uint8_t  bit;

    if (irq < 8) {
        port = PIC1_DATA;
        bit  = irq;
    } else {
        port = PIC2_DATA;
        bit  = (uint8_t)(irq - 8);
    }

    uint8_t mask = inb(port);
    outb(port, (uint8_t)(mask | (1u << bit)));
}

uint16_t pic_get_mask(void)
{
    /* Master = low byte (IRQ0-7), slave = high byte (IRQ8-15). */
    return (uint16_t)((uint16_t)inb(PIC1_DATA) | ((uint16_t)inb(PIC2_DATA) << 8));
}

void pic_disable(void) {
    outb(PIC1_DATA, 0xFF);
    outb(PIC2_DATA, 0xFF);
    extern void serial_write(const char*);
    serial_write("[pic] Legacy 8259 PICs successfully disabled.\n");
}
