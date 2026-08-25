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

static inline void outb(uint16_t port, uint8_t val)
{
    __asm__ volatile ("outb %0, %1" : : "a"(val), "Nd"(port));
}

static inline uint8_t inb(uint16_t port)
{
    uint8_t ret;
    __asm__ volatile ("inb %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}

static inline void io_wait(void)
{
    /* Standard PC "write to an unused port" trick to give the PIC time
     * to process each ICW before the next one — port 0x80 is
     * conventionally unused/safe for this on real PC hardware and in
     * both QEMU and VirtualBox. */
    outb(0x80, 0);
}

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
