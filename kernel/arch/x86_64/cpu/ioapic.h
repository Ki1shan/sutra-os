#ifndef BUDDY_IOAPIC_H
#define BUDDY_IOAPIC_H
#include <stdint.h>

void ioapic_init(void);
void ioapic_set_entry(uint8_t index, uint64_t data);
void ioapic_route_irq(uint8_t irq, uint8_t vector);
/* Nonzero once ioapic_init() has mapped the IOAPIC and it is delivering IRQs.
 * A device's init must NOT also unmask its PIC line in this state, or the legacy
 * 8259 delivers the same IRQ edge a second time (double delivery). */
int ioapic_active(void);

#endif
