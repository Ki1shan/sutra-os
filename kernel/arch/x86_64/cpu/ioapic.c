#include "ioapic.h"
#include "../acpi/acpi.h"
#include "../mm/vmm.h"
extern void serial_write(const char *);
extern void serial_write_hex64(uint64_t);
extern void serial_write_dec64(uint64_t);
#define HIGHER_HALF_OFFSET 0xffff800000000000ULL

static uint32_t *ioapic_base_ptr = 0;

static uint32_t ioapic_read(uint32_t reg) {
    if (!ioapic_base_ptr) return 0;
    *(volatile uint32_t *)ioapic_base_ptr = reg;
    return *(volatile uint32_t *)(ioapic_base_ptr + 4);
}

static void ioapic_write(uint32_t reg, uint32_t val) {
    if (!ioapic_base_ptr) return;
    *(volatile uint32_t *)ioapic_base_ptr = reg;
    *(volatile uint32_t *)(ioapic_base_ptr + 4) = val;
}

void ioapic_set_entry(uint8_t index, uint64_t data) {
    uint32_t reg = 0x10 + (index * 2);
    ioapic_write(reg, (uint32_t)data);
    ioapic_write(reg + 1, (uint32_t)(data >> 32));
}

#define IOAPIC_VIRT_BASE 0xFFFFC00000001000ULL

void ioapic_init(void) {
    if (acpi_ioapic_base == 0) {
        serial_write("[ioapic] I/O APIC base not found.\n");
        return;
    }

    extern uint64_t *vmm_get_active_pml4_virt(void);
    extern int vmm_map(uint64_t *, uint64_t, uint64_t, uint64_t);

    if (!vmm_map(vmm_get_active_pml4_virt(), IOAPIC_VIRT_BASE, acpi_ioapic_base & ~0xFFFULL, VMM_PRESENT | VMM_WRITE | VMM_PCD | VMM_PWT)) {
        serial_write("[ioapic] PANIC: Failed to map IOAPIC MMIO!\n");
        return;
    }
    serial_write("[ioapic] MMIO explicitly mapped as Strong Uncacheable (PCD|PWT) at VA ");
    serial_write_hex64(IOAPIC_VIRT_BASE);
    serial_write("\n");

    ioapic_base_ptr = (uint32_t *)(IOAPIC_VIRT_BASE + (acpi_ioapic_base & 0xFFFULL));
    
    uint32_t ver = ioapic_read(0x01);
    uint32_t max_intr = (ver >> 16) & 0xFF;

    serial_write("[ioapic] I/O APIC initialized, max intr: ");
    serial_write_hex64(max_intr);
    serial_write("\n");
    
    // Mask all interrupts by default
    for (uint32_t i = 0; i <= max_intr; i++) {
        ioapic_set_entry(i, 0x10000); // 0x10000 sets the mask bit
    }
}

int ioapic_active(void) { return ioapic_base_ptr != 0; }

void ioapic_route_irq(uint8_t irq, uint8_t vector) {
    uint32_t gsi;
    uint16_t flags;
    acpi_get_gsi(irq, &gsi, &flags);
    
    // Default ISA is active-high, edge-triggered.
    // flags bit 1:3 is polarity (01=high, 11=low)
    // flags bit 5:7 is trigger mode (01=edge, 11=level)
    uint64_t entry = vector;
    
    if ((flags & 0x03) == 0x03) entry |= (1ULL << 13); // Active low
    if ((flags & 0x0C) == 0x0C) entry |= (1ULL << 15); // Level triggered
    
    ioapic_set_entry(gsi, entry);
    
    serial_write("[ioapic] Routed IRQ ");
    serial_write_dec64(irq);
    serial_write(" -> GSI ");
    serial_write_dec64(gsi);
    serial_write(" (vector ");
    serial_write_dec64(vector);
    serial_write(", entry 0x");
    serial_write_hex64(entry);
    serial_write(")\n");
}
