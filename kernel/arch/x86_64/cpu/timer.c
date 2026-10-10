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
static uint32_t timer_frequency_hz = 0;

void timer_init(uint32_t frequency_hz)
{
    timer_frequency_hz = frequency_hz;
    uint32_t divisor = PIT_BASE_FREQUENCY / frequency_hz;
    outb(PIT_COMMAND, 0x36);
    io_wait();
    outb(PIT_CHANNEL0_DATA, (uint8_t)(divisor & 0xFF));
    io_wait();
    outb(PIT_CHANNEL0_DATA, (uint8_t)((divisor >> 8) & 0xFF));
    io_wait();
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

uint64_t timer_uptime_ms(void)
{
    return timer_ticks_to_ms(timer_get_ticks(), timer_frequency_hz);
}
