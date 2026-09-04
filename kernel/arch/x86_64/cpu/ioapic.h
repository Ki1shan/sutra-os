#ifndef BUDDY_IOAPIC_H
#define BUDDY_IOAPIC_H
#include <stdint.h>

void ioapic_init(void);
void ioapic_set_entry(uint8_t index, uint64_t data);
void ioapic_route_irq(uint8_t irq, uint8_t vector);

#endif
