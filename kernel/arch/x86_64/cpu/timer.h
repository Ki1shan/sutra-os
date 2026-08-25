/*
 * kernel/arch/x86_64/cpu/timer.h
 *
 * Minimal PIT (Programmable Interval Timer, port 0x40-0x43) driver.
 * Configures channel 0 for a periodic tick at a fixed frequency, which
 * fires as IRQ0 — remapped to vector 32 by pic.c, handled by idt.c's
 * timer_handler.
 */

#ifndef BUDDY_TIMER_H
#define BUDDY_TIMER_H

#include <stdint.h>

/* Configures PIT channel 0 for a periodic square-wave tick at
 * approximately the given frequency (Hz). Must be called before
 * interrupts are enabled (STI) — see kernel_main.c for call order. */
void timer_init(uint32_t frequency_hz);

/* Called by idt.c's timer interrupt handler on every IRQ0 — increments
 * the internal tick counter. Not meant to be called from anywhere else. */
void timer_tick(void);

/* Returns the number of timer ticks since timer_init(). */
uint64_t timer_get_ticks(void);

#endif /* BUDDY_TIMER_H */
