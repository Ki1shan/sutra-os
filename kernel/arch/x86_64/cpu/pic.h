/*
 * kernel/arch/x86_64/cpu/pic.h
 *
 * Minimal 8259 PIC (Programmable Interrupt Controller) driver.
 *
 * v0.3 used it only to remap IRQ0-15 away from vectors 8-15 (which collide with
 * CPU exception vectors 8-15 — Double Fault, Invalid TSS, etc.) to vectors
 * 32-47, then mask everything except IRQ0 (the timer). v0.5 G-A adds real
 * per-line unmask/mask so a device driver can enable its own IRQ once it has a
 * handler installed (keyboard IRQ1 in G-B; ATA/NIC lines later).
 *
 * STANDING SAFETY RULE: an unmasked IRQ with no installed IDT handler faults on
 * delivery. Unmask a line only after its handler is installed. (v0.3's "nothing
 * but the timer is ever unmasked" was simply the degenerate case of this rule.)
 */

#ifndef BUDDY_PIC_H
#define BUDDY_PIC_H

#include <stdint.h>

/* Remaps the PIC (IRQ0-15 -> vectors 32-47) and masks every IRQ except IRQ0
 * (timer). Must be called before idt_init() relies on anything IRQ-related and
 * before any hardware interrupt is enabled (STI) — see kernel_main.c for the
 * required call order. */
void pic_remap_and_mask(void);

/* Sends End-Of-Interrupt for the given IRQ line (0-15) — must be called at the
 * end of every hardware interrupt handler, or the PIC will never deliver another
 * interrupt on that line (or, for IRQ >= 8, on the slave PIC at all). */
void pic_send_eoi(int irq);

/* Unmask (enable) / mask (disable) a single IRQ line (0-15) in the PIC's
 * interrupt-mask register. Unmasking a slave line (>= 8) also unmasks the master
 * cascade line IRQ2, without which the slave's output never reaches the CPU. See
 * the SAFETY RULE above: only unmask a line whose handler is already installed. */
void pic_unmask_irq(uint8_t irq);
void pic_mask_irq(uint8_t irq);

/* Reads the current 16-bit interrupt-mask register (master = low byte, slave =
 * high byte); bit N set means IRQ N is masked. Used by the G-A device self-test
 * to verify the unmask/mask round-trip against the real hardware register. */
uint16_t pic_get_mask(void);

#endif /* BUDDY_PIC_H */

void pic_disable(void);
