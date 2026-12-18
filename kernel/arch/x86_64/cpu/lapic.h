#ifndef BUDDY_LAPIC_H
#define BUDDY_LAPIC_H
#include <stdint.h>

void lapic_init(void);
void lapic_timer_init(uint32_t frequency_hz);
void lapic_eoi(void);
uint32_t lapic_read(uint32_t reg);
void lapic_write(uint32_t reg, uint32_t val);

static inline uint32_t lapic_timer_count_for_rate(uint32_t ticks_per_second,
                                                   uint32_t frequency_hz)
{
    if (ticks_per_second == 0u || frequency_hz == 0u ||
        ticks_per_second < frequency_hz)
        return 0u;
    uint64_t count = ((uint64_t)ticks_per_second + frequency_hz / 2u) /
                     frequency_hz;
    if (count == 0u || count > UINT32_MAX) return 0u;
    return (uint32_t)count;
}

#endif
