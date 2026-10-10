/*
 * kernel/drivers/pci.h — v0.5 G-F minimal PCI configuration-space access.
 *
 * The networking stage (ADR-0018) needs to find an rtl8139 NIC on the PCI bus,
 * read its I/O BAR, and enable bus-mastering so it can DMA. That is all this
 * driver does: legacy 0xCF8/0xCFC configuration-space reads/writes, a brute-
 * force enumeration that finds the first device matching a (vendor, device) id,
 * and the command-register bit flip that turns on I/O + bus-master. No MSI, no
 * capability walk, no MMIO BAR mapping, no configuration of bridges — none of
 * which the polled rtl8139 needs (rule 5).
 *
 * Split like every other driver in this project (cf. ata.h): the pure, hardware-
 * independent bit layout — the CONFIG_ADDRESS dword format, BAR decoding, the
 * vendor/device/header-type field extraction — is `static inline` HERE and is
 * host-tested in tests/kernel/test_pci.c with no port I/O (rule 3). The actual
 * inl/outl mechanism in pci.c is proven only in real QEMU by net_selftest()
 * reading a real rtl8139's registers (reading the MAC back proves the whole
 * config path found the device and decoded its BAR correctly).
 */

#ifndef BUDDY_PCI_H
#define BUDDY_PCI_H

#include <stdint.h>

/* Legacy configuration-space I/O ports (32-bit, hence inl/outl — see io.h). */
#define PCI_CONFIG_ADDRESS 0xCF8
#define PCI_CONFIG_DATA    0xCFC

/* Configuration-space register offsets used here (all dword-addressable). */
#define PCI_OFF_VENDOR_DEVICE 0x00  /* [15:0] vendor, [31:16] device            */
#define PCI_OFF_COMMAND       0x04  /* [15:0] command, [31:16] status           */
#define PCI_OFF_CLASS_REV     0x08  /* [7:0] revision, [31:8] class/subclass/prog*/
#define PCI_OFF_HEADER_TYPE   0x0C  /* header type is byte 2 of this dword       */
#define PCI_OFF_BAR0          0x10  /* BAR0..BAR5 at 0x10,0x14,...,0x24          */
#define PCI_OFF_IRQ_LINE      0x3C  /* [7:0] interrupt line                      */

/* Command-register bits we set to let the NIC do I/O and bus-master DMA. */
#define PCI_CMD_IO_SPACE   (1u << 0)
#define PCI_CMD_MEM_SPACE  (1u << 1)
#define PCI_CMD_BUS_MASTER (1u << 2)

/* "No device" sentinel: a configuration read of an absent function returns
 * all-ones, so vendor id 0xFFFF means "nothing here". */
#define PCI_VENDOR_NONE 0xFFFF

/* A located PCI device, filled by pci_find_device(). */
struct pci_device {
    uint8_t  bus;
    uint8_t  slot;         /* a.k.a. device number, 0..31 */
    uint8_t  func;         /* 0..7                        */
    uint16_t vendor_id;
    uint16_t device_id;
    uint8_t  header_type;  /* low 7 bits; bit 7 (multifunction) already stripped */
    uint8_t  irq_line;
    uint32_t bar[6];       /* raw BAR dwords as read from config space           */
};

/* ---- pure bit layout (host-tested, no I/O) ---------------------------------*/

/*
 * Build the 32-bit value written to CONFIG_ADDRESS to select one dword of one
 * function's configuration space: bit 31 enable, [23:16] bus, [15:11] slot,
 * [10:8] func, [7:2] register (dword-aligned; low 2 bits forced 0). Pure.
 */
static inline uint32_t pci_config_address(uint8_t bus, uint8_t slot,
                                          uint8_t func, uint8_t offset)
{
    return (uint32_t)((1u << 31)
                      | ((uint32_t)bus  << 16)
                      | (((uint32_t)slot & 0x1F) << 11)
                      | (((uint32_t)func & 0x07) << 8)
                      | ((uint32_t)offset & 0xFC));
}

/* Field extraction from the 0x00 dword. */
static inline uint16_t pci_vendor_of(uint32_t dword0) { return (uint16_t)(dword0 & 0xFFFF); }
static inline uint16_t pci_device_of(uint32_t dword0) { return (uint16_t)(dword0 >> 16); }

/* Header type is the third byte of the 0x0C dword; bit 7 flags a multifunction
 * device, the low 7 bits are the layout type (0 = normal). Pure. */
static inline uint8_t pci_header_type_of(uint32_t dword_c) { return (uint8_t)((dword_c >> 16) & 0xFF); }
static inline int     pci_is_multifunction(uint32_t dword_c) { return (pci_header_type_of(dword_c) & 0x80) != 0; }

/* BAR decoding. An I/O BAR has bit 0 set; its port base is the dword with the
 * low 2 bits masked off. A memory BAR has bit 0 clear; its base masks the low 4
 * bits. Pure — the rtl8139 uses an I/O BAR (BAR0). */
static inline int      pci_bar_is_io(uint32_t bar)   { return (bar & 0x1) != 0; }
static inline uint16_t pci_bar_io_base(uint32_t bar) { return (uint16_t)(bar & 0xFFFCu); }
static inline uint32_t pci_bar_mem_base(uint32_t bar){ return bar & 0xFFFFFFF0u; }

/* Class code lives in the top 24 bits of the 0x08 dword ([31:8] =
 * class/subclass/prog-IF, [7:0] = revision). xHCI is class 0x0C0330. Pure. */
static inline uint32_t pci_class_of(uint32_t dword8) { return dword8 >> 8; }

/* A 64-bit memory BAR advertises itself in the type field (bits [2:1] == 0b10,
 * i.e. the low nibble reads 0x4 for a non-prefetchable 64-bit BAR, 0xC when
 * prefetchable). Its full base is this BAR's [31:4] combined with the NEXT
 * BAR dword shifted up 32 — xHCI's BAR0 is such a 64-bit MMIO BAR. Pure. */
static inline int pci_bar_is_mem64(uint32_t bar) { return !pci_bar_is_io(bar) && ((bar & 0x6u) == 0x4u); }
static inline uint64_t pci_bar_mem_base64(uint32_t bar_lo, uint32_t bar_hi)
{
    return ((uint64_t)(bar_lo & 0xFFFFFFF0u)) | ((uint64_t)bar_hi << 32);
}

/* A memory (MMIO) BAR — bit0 clear — regardless of 32- vs 64-bit width. The
 * xHCI spec does NOT mandate a 64-bit BAR: QEMU's qemu-xhci advertises a 64-bit
 * BAR0, but VirtualBox's xHCI advertises a 32-bit one (type bits [2:1]==00).
 * Both are legal, so a driver must accept either. Pure. */
static inline int pci_bar_is_mem(uint32_t bar) { return !pci_bar_is_io(bar); }
/* Full MMIO base for a BAR of either width: for a 64-bit BAR combine the high
 * dword, for a 32-bit BAR the base is just this dword masked (high bits 0, which
 * also keeps it <4 GiB — the PMM/DMA ceiling, ADR-0008). Pure. */
static inline uint64_t pci_bar_mem_base_any(uint32_t bar_lo, uint32_t bar_hi)
{
    return pci_bar_is_mem64(bar_lo) ? pci_bar_mem_base64(bar_lo, bar_hi)
                                    : (uint64_t)pci_bar_mem_base(bar_lo);
}

/* ---- mechanism (pci.c, QEMU-only — real port I/O) --------------------------*/

/* Read/write one dword of configuration space. */
uint32_t pci_config_read32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset);
void     pci_config_write32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset, uint32_t val);

/* Brute-force enumerate every bus/slot/function and fill *out with the FIRST
 * device whose (vendor, device) ids match. Returns 1 if found, 0 otherwise.
 * Skips absent functions (vendor 0xFFFF) and only probes functions 1..7 of a
 * device that advertises multifunction. */
int pci_find_device(uint16_t vendor, uint16_t device, struct pci_device *out);

/* Brute-force enumerate every bus/slot/function and fill *out with the FIRST
 * device whose 24-bit class code (class/subclass/prog-IF) matches class24.
 * Returns 1 if found, 0 otherwise. Same scan as pci_find_device, matching on
 * pci_class_of(0x08 dword) instead of vendor/device — this is how the xHCI
 * controller is located, since its vendor/device id varies by emulator/board
 * but its class (0x0C0330) is fixed by the USB spec. */
int pci_find_class(uint32_t class24, struct pci_device *out);

/* Set I/O-space-enable and bus-master-enable in the device's command register
 * (read-modify-write, leaving the other bits alone). Required before the NIC
 * can accept register writes and DMA into host memory. */
void pci_enable_bus_master_io(const struct pci_device *dev);

/* Set MEMORY-space-enable and bus-master-enable (read-modify-write). The MMIO
 * counterpart of pci_enable_bus_master_io: xHCI is programmed through its MMIO
 * BAR, not an I/O BAR, so it needs the memory-space bit, not the I/O bit. */
void pci_enable_mem_bus_master(const struct pci_device *dev);

#endif /* BUDDY_PCI_H */
