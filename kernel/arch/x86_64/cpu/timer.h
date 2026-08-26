/*
 * kernel/arch/x86_64/cpu/timer.h
 *
 * Minimal PIT (Programmable Interval Timer, port 0x40-0x43) driver.
 * Configures channel 0 for a periodic tick at a fixed frequency, which
 * fires as IRQ0 — remapped to vector 32 by pic.c, handled by the
 * hand-written preemptive ISR (timer_isr.asm -> timer_tick()).
 *
 * v0.5 G-A layers the "timer" milestone's timekeeping conveniences on top of the
 * raw tick counter: the configured frequency, a monotonic uptime in ms, and the
 * pure tick->ms conversion (kept inline + host-tested). Wall-clock date/time is a
 * separate device — the CMOS RTC in kernel/drivers/rtc.c.
 */

#ifndef BUDDY_TIMER_H
#define BUDDY_TIMER_H

#include <stdint.h>

/* Configures PIT channel 0 for a periodic square-wave tick at
 * approximately the given frequency (Hz). Must be called before
 * interrupts are enabled (STI) — see kernel_main.c for call order. */
void timer_init(uint32_t frequency_hz);

/* Called by the timer interrupt handler on every IRQ0 — increments
 * the internal tick counter. Not meant to be called from anywhere else. */
void timer_tick(void);

/* Returns the number of timer ticks since timer_init(). */
uint64_t timer_get_ticks(void);

/* Returns the frequency (Hz) timer_init() was configured with, or 0 if it has
 * not been called yet. */
uint32_t timer_get_frequency(void);

/* Monotonic uptime in milliseconds since timer_init(), derived from the tick
 * counter (see timer.c). Advances only while interrupts are enabled. */
uint64_t timer_uptime_ms(void);

/*
 * Pure tick -> millisecond conversion, host-tested (tests/kernel/test_devices.c).
 * Kept inline in the header (no hardware dependency) so the host suite can
 * exercise it without linking the PIT driver — this project's established
 * host-test-the-math-in-the-.h convention (cf. vmm.h, gdt.h). The hz==0 guard
 * makes a call before timer_init() return 0 rather than divide by zero.
 */
static inline uint64_t timer_ticks_to_ms(uint64_t ticks, uint32_t hz)
{
    return hz ? (ticks * 1000ull) / hz : 0ull;
}

#endif /* BUDDY_TIMER_H */
