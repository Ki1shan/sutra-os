/*
 * kernel/arch/x86_64/cpu/timer.h
 *
 * PIT (Programmable Interval Timer) driver and monotonic tick counter.
 * The PIT provides the early boot reference; after SMP bring-up, timer_tick()
 * is driven by the BSP's calibrated LAPIC timer.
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

/* Returns the current tick frequency, or 0 when precise uptime is unavailable. */
uint32_t timer_get_frequency(void);

/* Set the frequency of the active timer source. Used when boot switches from
 * the PIT reference to the calibrated LAPIC periodic timer. */
void timer_set_frequency_hz(uint32_t frequency_hz);

static inline uint32_t timer_aggregate_frequency_hz(uint32_t per_cpu_hz,
                                                     uint32_t cpu_count)
{
    uint64_t aggregate = (uint64_t)per_cpu_hz * cpu_count;
    return aggregate <= UINT32_MAX ? (uint32_t)aggregate : 0u;
}

/* Monotonic uptime in milliseconds since timer_init(), derived from BSP ticks.
 * LAPIC ticks from each online CPU are aggregated and scaled to a single time
 * base. Advances only while interrupts are enabled. */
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
