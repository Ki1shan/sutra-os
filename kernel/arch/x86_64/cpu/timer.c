/*
 * kernel/arch/x86_64/cpu/timer.c
 *
 * See timer.h. Standard PIT programming sequence — fixed PC hardware
 * behavior (channel 0, mode 3 square wave, base frequency 1193182 Hz),
 * same confidence level as pic.c's remap sequence.
 */

#include "timer.h"
#include <stdint.h>

#define PIT_CHANNEL0_DATA 0x40
#define PIT_COMMAND       0x43

#define PIT_BASE_FREQUENCY 1193182u

static volatile uint64_t timer_ticks = 0;

static inline void outb(uint16_t port, uint8_t val)
{
    __asm__ volatile ("outb %0, %1" : : "a"(val), "Nd"(port));
}

void timer_init(uint32_t frequency_hz)
{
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
