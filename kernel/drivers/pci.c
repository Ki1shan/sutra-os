/*
 * kernel/drivers/pci.c — v0.5 G-F PCI configuration-space mechanism.
 *
 * The privileged half of the minimal PCI driver: the actual 0xCF8/0xCFC port
 * I/O, the bus/slot/function enumeration, and the command-register flip. Every
 * bit layout it relies on (the CONFIG_ADDRESS format, BAR/vendor/header-type
 * decoding) is the host-tested pure logic in pci.h; this file only issues the
 * inl/outl. Proven in QEMU by net_selftest() reading a real rtl8139's MAC — if
 * the enumeration or BAR decode were wrong the driver would not find the card
 * or would read its registers from the wrong ports.
 *
 * All reads are safe with interrupts masked (they run in the boot self-test
 * window) and terminate — the scan is a bounded triple loop, no polling.
 */

#include "pci.h"
#include "../arch/x86_64/cpu/io.h"

uint32_t pci_config_read32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset)
{
    outl(PCI_CONFIG_ADDRESS, pci_config_address(bus, slot, func, offset));
    return inl(PCI_CONFIG_DATA);
}

void pci_config_write32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset, uint32_t val)
{
    outl(PCI_CONFIG_ADDRESS, pci_config_address(bus, slot, func, offset));
    outl(PCI_CONFIG_DATA, val);
}

/* Fill *out from a function known to be present (vendor already read as d0). */
static void pci_fill(struct pci_device *out, uint8_t bus, uint8_t slot,
                     uint8_t func, uint32_t d0)
{
    out->bus       = bus;
    out->slot      = slot;
    out->func      = func;
    out->vendor_id = pci_vendor_of(d0);
    out->device_id = pci_device_of(d0);

    uint32_t dc = pci_config_read32(bus, slot, func, PCI_OFF_HEADER_TYPE);
    out->header_type = (uint8_t)(pci_header_type_of(dc) & 0x7F);

    for (uint8_t i = 0; i < 6; i++) {
        out->bar[i] = pci_config_read32(bus, slot, func, (uint8_t)(PCI_OFF_BAR0 + i * 4u));
    }
    out->irq_line = (uint8_t)(pci_config_read32(bus, slot, func, PCI_OFF_IRQ_LINE) & 0xFF);
}

int pci_find_device(uint16_t vendor, uint16_t device, struct pci_device *out)
{
    for (uint16_t bus = 0; bus < 256; bus++) {
        for (uint8_t slot = 0; slot < 32; slot++) {
            /* Function 0 first: if absent, the whole slot is absent. */
            uint32_t d0 = pci_config_read32((uint8_t)bus, slot, 0, PCI_OFF_VENDOR_DEVICE);
            if (pci_vendor_of(d0) == PCI_VENDOR_NONE) {
                continue;
            }

            uint32_t dc0 = pci_config_read32((uint8_t)bus, slot, 0, PCI_OFF_HEADER_TYPE);
            uint8_t last_func = pci_is_multifunction(dc0) ? 7 : 0;

            for (uint8_t func = 0; func <= last_func; func++) {
                uint32_t d = (func == 0)
                    ? d0
                    : pci_config_read32((uint8_t)bus, slot, func, PCI_OFF_VENDOR_DEVICE);
                if (pci_vendor_of(d) == PCI_VENDOR_NONE) {
                    continue;
                }
                if (pci_vendor_of(d) == vendor && pci_device_of(d) == device) {
                    pci_fill(out, (uint8_t)bus, slot, func, d);
                    return 1;
                }
            }
        }
    }
    return 0;
}

void pci_enable_bus_master_io(const struct pci_device *dev)
{
    uint32_t cmd_status = pci_config_read32(dev->bus, dev->slot, dev->func, PCI_OFF_COMMAND);
    /* Command is the low 16 bits; status the high 16. Set our two enable bits
     * in the command half without disturbing status (which is write-1-to-clear
     * — writing back the value we just read leaves it unchanged). */
    cmd_status |= (PCI_CMD_IO_SPACE | PCI_CMD_BUS_MASTER);
    pci_config_write32(dev->bus, dev->slot, dev->func, PCI_OFF_COMMAND, cmd_status);
}

int pci_find_class(uint32_t class24, struct pci_device *out)
{
    for (uint16_t bus = 0; bus < 256; bus++) {
        for (uint8_t slot = 0; slot < 32; slot++) {
            uint32_t d0 = pci_config_read32((uint8_t)bus, slot, 0, PCI_OFF_VENDOR_DEVICE);
            if (pci_vendor_of(d0) == PCI_VENDOR_NONE) {
                continue;
            }
            uint32_t dc0 = pci_config_read32((uint8_t)bus, slot, 0, PCI_OFF_HEADER_TYPE);
            uint8_t last_func = pci_is_multifunction(dc0) ? 7 : 0;

            for (uint8_t func = 0; func <= last_func; func++) {
                uint32_t d = (func == 0)
                    ? d0
                    : pci_config_read32((uint8_t)bus, slot, func, PCI_OFF_VENDOR_DEVICE);
                if (pci_vendor_of(d) == PCI_VENDOR_NONE) {
                    continue;
                }
                uint32_t cr = pci_config_read32((uint8_t)bus, slot, func, PCI_OFF_CLASS_REV);
                if (pci_class_of(cr) == class24) {
                    pci_fill(out, (uint8_t)bus, slot, func, d);
                    return 1;
                }
            }
        }
    }
    return 0;
}

void pci_enable_mem_bus_master(const struct pci_device *dev)
{
    uint32_t cmd_status = pci_config_read32(dev->bus, dev->slot, dev->func, PCI_OFF_COMMAND);
    cmd_status |= (PCI_CMD_MEM_SPACE | PCI_CMD_BUS_MASTER);
    pci_config_write32(dev->bus, dev->slot, dev->func, PCI_OFF_COMMAND, cmd_status);
}
