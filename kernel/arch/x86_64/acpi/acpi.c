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
/* Cached at acpi_init() so acpi_shutdown() never has to walk the RSDT/XSDT
 * from a context that may already be tearing the system down. */
static struct fadt *g_fadt = NULL;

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

static uint32_t rd32_unaligned(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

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
    
    /* Cache the FADT now: acpi_shutdown() needs PM1a/PM1b + SMI command ports,
     * and if shutdown ever runs late we don't want to depend on table walking. */
    g_fadt = (struct fadt *)acpi_find_table("FACP");
    if (g_fadt) {
        serial_write("[acpi] FADT cached: PM1a_cnt=");
        serial_write_hex64(g_fadt->pm1a_control_block);
        serial_write(" SMI_cmd=");
        serial_write_hex64(g_fadt->smi_command_port);
        serial_write("\n");
    } else {
        serial_write("[acpi] No FADT found at init; shutdown will not be available.\n");
    }
    
    parse_madt();
}

/*
 * Find the SLP_TYP value for the S5 (soft-off) sleep state.
 *
 * The firmware declares it in the DSDT as:  Name(\_S5, Package(n){val, ...})
 * which is encoded in AML as:
 *
 *     0x08  '_' 'S' '5' '_'  0x12 <pkg-length> <num-elements> <element...>
 *     (NameOp) (-------name-------) (PackageOp)
 *
 * The element is usually ByteConst (0x0A value), but QEMU/VirtualBox firmwares
 * have been seen emitting ZeroOp/OneOp for small values, so all three are
 * handled. Only the first element (SLP_TYPa) is read — that is the one PM1a
 * control block wants. Returns 0 on success and stores the value in *slp_typ.
 *
 * Why scan instead of hardcode: SLP_TYP is firmware-specific. QEMU i440fx,
 * q35 and VirtualBox use different values, and a wrong guess either does
 * nothing or puts the machine into a state it cannot leave. Parsing the DSDT
 * is the only answer that works on all of them.
 */
static int acpi_find_s5_slp_typ(uint8_t *slp_typ) {
    *slp_typ = 0;
    if (!g_fadt || g_fadt->dsdt == 0) {
        serial_write("[acpi] No DSDT pointer in FADT; cannot find \\_S5_.\n");
        return -1;
    }

    const uint8_t *dsdt =
        (const uint8_t *)((uint64_t)g_fadt->dsdt + HIGHER_HALF_OFFSET);
    uint32_t len = 36; /* sizeof(struct acpi_sdt_header); header sanity below */
    {
        /* Read the real length from the DSDT header, bounded so a corrupt
         * table can never walk us off the mapping. */
        uint32_t declared = rd32_unaligned(dsdt + 4);
        if (declared >= 36 && declared <= 0x00100000u) {
            len = declared;
        }
    }

    for (uint32_t i = 0; i + 7 < len; i++) {
        if (dsdt[i]     != 0x08 || /* NameOp            */
            dsdt[i + 1] != 0x5F || dsdt[i + 2] != 'S' ||
            dsdt[i + 3] != '5'  || dsdt[i + 4] != 0x5F ||
            dsdt[i + 5] != 0x12) { /* PackageOp      */
            continue;
        }

        /* Skip the package length encoding: 1 byte when the top bits are 00,
         * otherwise (top-bits + 1) bytes total. We only need to get past it. */
        uint32_t j = i + 6;
        uint8_t len_byte = dsdt[j++];
        if (len_byte & 0x80) {
            j += (uint32_t)((len_byte >> 6) & 0x3u); /* extra length bytes */
        }

        if (j >= len) { return -1; }
        /* num_elements — ignored: SLP_TYPa is always element 0. */
        j++;
        if (j >= len) { return -1; }

        switch (dsdt[j]) {
        case 0x00: /* ZeroOp */
            *slp_typ = 0;
            return 0;
        case 0x01: /* OneOp */
            *slp_typ = 1;
            return 0;
        case 0x0A: /* ByteConst */
            if (j + 1 >= len) { return -1; }
            *slp_typ = dsdt[j + 1];
            return 0;
        default:
            /* Word/dword/string packages: not a shape any x86 firmware uses
             * for \_S5_. Report failure honestly instead of guessing. */
            serial_write("[acpi] \\_S5_ package element type 0x");
            serial_write_hex64(dsdt[j]);
            serial_write(" not handled\n");
            return -1;
        }
    }

    serial_write("[acpi] No \\_S5_ package found in DSDT.\n");
    return -1;
}

void acpi_shutdown(void) {
    struct fadt *fadt = g_fadt;
    if (!fadt) {
        /* acpi_init never ran or failed. One last direct lookup, then stop. */
        fadt = (struct fadt *)acpi_find_table("FACP");
        if (fadt) { g_fadt = fadt; }
    }
    if (!fadt) {
        serial_write("[acpi] No FADT found, cannot shutdown.\n");
        return;
    }

    /* Enter ACPI mode if the firmware demands it (SMI command + value set).
     * Most VM firmwares are already in ACPI mode; this is a no-op there. */
    if (fadt->smi_command_port && fadt->acpi_enable) {
        outb(fadt->smi_command_port, fadt->acpi_enable);
        /* SCI_EN is bit 0 of the PM1 event block. Wait bounded, not forever:
         * a firmware that never enables must not hang the shutdown path. */
        if (fadt->pm1a_event_block) {
            for (int i = 0; i < 100000; i++) {
                if (inw(fadt->pm1a_event_block) & 0x1u) { break; }
            }
        }
    }

    uint8_t slp_typ = 0;
    int have_s5 = (acpi_find_s5_slp_typ(&slp_typ) == 0);
    if (have_s5) {
        serial_write("[acpi] \\_S5_ SLP_TYP parsed as ");
        serial_write_dec64(slp_typ);
        serial_write(" - shutting down.\n");
    } else {
        /* No parseable \_S5_: try the two values VM firmwares historically
         * ship, oldest QEMU/Bochs (5) then VirtualBox/others (1->0). This is
         * a fallback, not the path of truth. */
        serial_write("[acpi] WARNING: \\_S5_ unavailable, falling back to "
                     "hardcoded SLP_TYP values.\n");
    }

    /* The spec requires SLP_TYP and SLP_EN in ONE write to the control block.
     * Two writes (type, then enable) can sleep the machine with a stale type. */
    uint16_t typ_values[3];
    int n = 0;
    if (have_s5) {
        typ_values[n++] = (uint16_t)(slp_typ & 0x7u);
    } else {
        typ_values[n++] = 5;
        typ_values[n++] = 0;
        typ_values[n++] = 1;
    }

    for (int k = 0; k < n; k++) {
        uint16_t val = (uint16_t)((typ_values[k] << 10) | (1u << 13));
        if (fadt->pm1a_control_block) {
            outw(fadt->pm1a_control_block, val);
        }
        if (fadt->pm1b_control_block) {
            outw(fadt->pm1b_control_block, val);
        }
        /* A correct firmware powers off here. If we are still running, the
         * next candidate gets its chance. */
        for (volatile int i = 0; i < 1000000; i++) { }
    }

    serial_write("[acpi] Shutdown write did not power off the machine.\n");
}
