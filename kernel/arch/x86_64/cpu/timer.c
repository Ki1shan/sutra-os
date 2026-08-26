/*
 * kernel/arch/x86_64/cpu/timer.c
 *
 * See timer.h. Standard PIT programming sequence — fixed PC hardware
 * behavior (channel 0, mode 3 square wave, base frequency 1193182 Hz),
 * same confidence level as pic.c's remap sequence.
 */

#include "timer.h"
#include "io.h"
#include <stdint.h>

#define PIT_CHANNEL0_DATA 0x40
#define PIT_COMMAND       0x43

#define PIT_BASE_FREQUENCY 1193182u

static volatile uint64_t timer_ticks = 0;
static uint32_t timer_frequency_hz = 0; /* recorded by timer_init() for uptime math */

void timer_init(uint32_t frequency_hz)
{
    timer_frequency_hz = frequency_hz;
    uint32_t divisor = PIT_BASE_FREQUENCY / frequency_hz;

    /* Channel 0, low+high byte access, mode 3 (square wave), binary mode */
    outb(PIT_COMMAND, 0x36);

    outb(PIT_CHANNEL0_DATA, (uint8_t)(divisor & 0xFF));
    outb(PIT_CHANNEL0_DATA, (uint8_t)((divisor >> 8) & 0xFF));
}

void timer_tick(void)
{
    timer_ticks++;
}

uint64_t timer_get_ticks(void)
{
    return timer_ticks;
}

uint32_t timer_get_frequency(void)
{
    return timer_frequency_hz;
}

/*
 * Monotonic uptime in milliseconds, derived from the live PIT tick counter and
 * the frequency timer_init() was configured with. The pure tick->ms conversion
 * lives in timer.h (timer_ticks_to_ms) and is host-tested; this wrapper just
 * supplies the recorded frequency. Advances only once interrupts are enabled
 * (the PIT IRQ increments the counter) — its runtime liveness is demonstrated by
 * the end-of-boot preemption demo, which logs thousands of ticks.
 */
uint64_t timer_uptime_ms(void)
{
    return timer_ticks_to_ms(timer_get_ticks(), timer_frequency_hz);
}
