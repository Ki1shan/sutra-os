/*
 * kernel/arch/x86_64/cpu/pic.h
 *
 * Minimal 8259 PIC (Programmable Interrupt Controller) driver. v0.3's
 * only use for it: remap IRQ0-15 away from vectors 8-15 (which collide
 * with CPU exception vectors 8-15 — Double Fault, Invalid TSS, Segment
 * Not Present, Stack-Segment Fault, General Protection Fault) to
 * vectors 32-47, then mask everything except IRQ0 (the timer). No other
 * device (keyboard, etc.) is ever unmasked — v0.3 has no driver for
 * anything else, and leaving an IRQ unmasked with no handler for it
 * would be a real hazard, not just unused code.
 */

#ifndef BUDDY_PIC_H
#define BUDDY_PIC_H

/* Remaps the PIC and masks every IRQ except IRQ0 (timer). Must be
 * called before idt_init() unmasks/relies on anything IRQ-related, and
 * before any hardware interrupt is enabled (STI) — see kernel_main.c
 * for the required call order. */
void pic_remap_and_mask(void);

/* Sends End-Of-Interrupt for the given IRQ line (0-15) — must be called
 * at the end of every hardware interrupt handler, or the PIC will never
 * deliver another interrupt on that line (or, for IRQ >= 8, on the
 * slave PIC at all). */
void pic_send_eoi(int irq);

#endif /* BUDDY_PIC_H */
