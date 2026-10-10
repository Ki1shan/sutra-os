#include "acpi.h"
#include "../mm/vmm.h"
#include "../cpu/io.h"
#include "../../../drivers/serial.h"
#include <stddef.h>
extern void serial_write(const char *);
extern void serial_write_hex64(uint64_t);
extern void serial_write_dec64(uint64_t);
#define HIGHER_HALF_OFFSET 0xffff800000000000ULL

static struct rsdp_descriptor2 *rsdp = NULL;
static struct acpi_sdt_header *root_sdt = NULL;
static int is_xsdt = 0;

uint32_t acpi_lapic_base = 0;
uint32_t acpi_ioapic_base = 0;
uint32_t acpi_ioapic_id = 0;

static int do_checksum(struct acpi_sdt_header *table) {
    uint8_t sum = 0;
    for (uint32_t i = 0; i < table->length; i++) {
        sum += ((uint8_t *)table)[i];
    }
    return sum == 0;
}

static int memcmp(const void *s1, const void *s2, size_t n) {
    const uint8_t *p1 = s1;
    const uint8_t *p2 = s2;
    for (size_t i = 0; i < n; i++) {
        if (p1[i] != p2[i]) return p1[i] - p2[i];
    }
    return 0;
}

void *acpi_find_table(const char *signature) {
    if (!root_sdt) return NULL;
    
    int entries = (root_sdt->length - sizeof(struct acpi_sdt_header)) / (is_xsdt ? 8 : 4);
    for (int i = 0; i < entries; i++) {
        struct acpi_sdt_header *header;
        if (is_xsdt) {
            uint64_t *xsdt = (uint64_t *)((uint8_t *)root_sdt + sizeof(struct acpi_sdt_header));
            header = (struct acpi_sdt_header *)(xsdt[i] + HIGHER_HALF_OFFSET);
        } else {
            uint32_t *rsdt = (uint32_t *)((uint8_t *)root_sdt + sizeof(struct acpi_sdt_header));
            header = (struct acpi_sdt_header *)((uint64_t)rsdt[i] + HIGHER_HALF_OFFSET);
        }
        
        if (memcmp(header->signature, signature, 4) == 0) {
            if (do_checksum(header)) {
                return header;
            } else {
                serial_write("[acpi] Found ");
                serial_write(signature);
                serial_write(" but checksum failed\n");
            }
        }
    }
    return NULL;
}

uint32_t acpi_irq_to_gsi[16];
uint16_t acpi_irq_flags[16];

void acpi_get_gsi(uint8_t irq, uint32_t *gsi, uint16_t *flags) {
    if (irq < 16) {
        *gsi = acpi_irq_to_gsi[irq];
        *flags = acpi_irq_flags[irq];
    } else {
        *gsi = irq;
        *flags = 0;
    }
}

static void parse_madt(void) {
    struct madt_header *madt = acpi_find_table("APIC");
    if (!madt) {
        serial_write("[acpi] No MADT found. System is not ACPI compliant.\n");
        return;
    }
    
    acpi_lapic_base = madt->local_apic_address;
    
    // Initialize default ISA mappings (1:1)
    for (int i = 0; i < 16; i++) {
        acpi_irq_to_gsi[i] = i;
        acpi_irq_flags[i] = 0;
    }
    
    uint8_t *ptr = (uint8_t *)madt + sizeof(struct madt_header);
    uint8_t *end = (uint8_t *)madt + madt->header.length;
    
    while (ptr < end) {
        struct madt_record_header *record = (struct madt_record_header *)ptr;
        switch (record->type) {
            case 0: { // Local APIC
                struct madt_local_apic *lapic = (struct madt_local_apic *)ptr;
                serial_write("[acpi] Found LAPIC Processor ID: ");
                serial_write_dec64(lapic->acpi_processor_id);
                serial_write(" APIC ID: ");
                serial_write_dec64(lapic->apic_id);
                serial_write("\n");
                extern void smp_register_cpu(uint32_t, uint32_t);
                smp_register_cpu(lapic->apic_id, lapic->acpi_processor_id);
                break;
            }
            case 1: { // I/O APIC
                struct madt_io_apic *ioapic = (struct madt_io_apic *)ptr;
                if (acpi_ioapic_base == 0) { // Take the first one for now
                    acpi_ioapic_base = ioapic->io_apic_address;
                    acpi_ioapic_id = ioapic->io_apic_id;
                    serial_write("[acpi] Found I/O APIC ID: ");
                    serial_write_dec64(acpi_ioapic_id);
                    serial_write(" at ");
                    serial_write_hex64(acpi_ioapic_base);
                    serial_write("\n");
                }
                break;
            }
            case 2: { // Interrupt Source Override
                struct madt_iso *iso = (struct madt_iso *)ptr;
                if (iso->irq_source < 16) {
                    acpi_irq_to_gsi[iso->irq_source] = iso->gsi;
                    acpi_irq_flags[iso->irq_source] = iso->flags;
                    serial_write("[acpi] IRQ ");
                    serial_write_dec64(iso->irq_source);
                    serial_write(" overridden to GSI ");
                    serial_write_dec64(iso->gsi);
                    serial_write(" (flags: 0x");
                    serial_write_hex64(iso->flags);
                    serial_write(")\n");
                }
                break;
            }
        }
        ptr += record->length;
    }
}

void acpi_init(void *rsdp_address) {
    if (!rsdp_address) {
        serial_write("[acpi] No RSDP provided by bootloader.\n");
        return;
    }
    
    rsdp = (struct rsdp_descriptor2 *)rsdp_address;
    
    if (rsdp->first_part.revision >= 2 && rsdp->xsdt_address != 0) {
        is_xsdt = 1;
        root_sdt = (struct acpi_sdt_header *)(rsdp->xsdt_address + HIGHER_HALF_OFFSET);
        serial_write("[acpi] Using XSDT at ");
        serial_write_hex64(rsdp->xsdt_address);
        serial_write("\n");
    } else {
        is_xsdt = 0;
        root_sdt = (struct acpi_sdt_header *)((uint64_t)rsdp->first_part.rsdt_address + HIGHER_HALF_OFFSET);
        serial_write("[acpi] Using RSDT at ");
        serial_write_hex64(rsdp->first_part.rsdt_address);
        serial_write("\n");
    }
    
    if (!do_checksum(root_sdt)) {
        serial_write("[acpi] ERROR: Root SDT checksum failed!\n");
        root_sdt = NULL;
        return;
    }
    
    parse_madt();
}

struct fadt {
    struct acpi_sdt_header header;
    uint32_t firmware_ctrl;
    uint32_t dsdt;
    uint8_t reserved;
    uint8_t preferred_power_management;
    uint16_t sci_interrupt;
    uint32_t smi_command_port;
    uint8_t acpi_enable;
    uint8_t acpi_disable;
    uint8_t s4_bios_req;
    uint8_t pstate_control;
    uint32_t pm1a_event_block;
    uint32_t pm1b_event_block;
    uint32_t pm1a_control_block;
    uint32_t pm1b_control_block;
    /* other fields omitted for brevity */
} __attribute__((packed));

void acpi_shutdown(void) {
    struct fadt *fadt = (struct fadt *)acpi_find_table("FACP");
    if (!fadt) {
        serial_write("[acpi] No FADT found, cannot shutdown.\n");
        return;
    }
    
    // Send ACPI ENABLE
    if (fadt->smi_command_port && fadt->acpi_enable) {
        outb(fadt->smi_command_port, fadt->acpi_enable);
        for (volatile int i=0; i<100000; i++) {} // brief delay
    }
    
    // S5 sleep type for VirtualBox / QEMU
    // Usually bit 10-12 contains the SLP_TYPa. In VirtualBox/QEMU, outw(pm1a_control_block, 0x2000 | (5<<10)) works
    if (fadt->pm1a_control_block) {
        outw(fadt->pm1a_control_block, (1<<13) | (5<<10));
        // Also try 0<<10 just in case
        outw(fadt->pm1a_control_block, (1<<13) | (0<<10));
    }
}
