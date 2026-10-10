/*
 * tests/kernel/test_pci.c — host unit tests for the pure PCI logic in pci.h.
 *
 * pci.h's bit layout (the CONFIG_ADDRESS dword format, vendor/device/header-type
 * field extraction, BAR decoding) is hardware-independent and compiled/executed
 * here on the host with no port I/O — the inl/outl mechanism in pci.c is proven
 * only in QEMU by net_selftest(). Build/run:
 *   gcc -Wall -Wextra -Ikernel/include -o /tmp/test_pci tests/kernel/test_pci.c
 *   /tmp/test_pci
 */

#include <stdio.h>
#include <stdint.h>
#include "../../kernel/drivers/pci.h"

static int tests_run = 0;
static int tests_failed = 0;

#define CHECK(cond, msg) do { \
    tests_run++; \
    if (!(cond)) { tests_failed++; printf("FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); } \
    else { printf("PASS: %s\n", msg); } \
} while (0)

static void test_config_address(void)
{
    printf("\n-- pci_config_address: CONFIG_ADDRESS dword layout --\n");

    /* Enable bit (31) is always set. */
    CHECK((pci_config_address(0, 0, 0, 0) & 0x80000000u) != 0, "enable bit 31 is set");

    /* Bus 0, slot 3, func 0, offset 0 -> slot in bits 15:11. */
    CHECK(pci_config_address(0, 3, 0, 0) == (0x80000000u | (3u << 11)),
          "slot occupies bits 15:11");

    /* Bus 1 in bits 23:16. */
    CHECK(pci_config_address(1, 0, 0, 0) == (0x80000000u | (1u << 16)),
          "bus occupies bits 23:16");

    /* Func 5 in bits 10:8. */
    CHECK(pci_config_address(0, 0, 5, 0) == (0x80000000u | (5u << 8)),
          "func occupies bits 10:8");

    /* Offset's low two bits are forced to zero (dword-aligned). */
    CHECK(pci_config_address(0, 0, 0, 0x0F) == (0x80000000u | 0x0Cu),
          "offset is masked to a dword boundary (0x0F -> 0x0C)");
    CHECK((pci_config_address(0, 0, 0, 0x3D) & 0x3u) == 0,
          "offset low two bits always zero");

    /* A fully-populated address composes without field bleed. */
    CHECK(pci_config_address(0xAB, 0x1F, 0x07, 0x40)
          == (0x80000000u | (0xABu << 16) | (0x1Fu << 11) | (0x07u << 8) | 0x40u),
          "all fields compose without overlap");
}

static void test_field_extraction(void)
{
    printf("\n-- vendor/device/header-type extraction --\n");

    /* dword0 = device<<16 | vendor. RTL8139 = vendor 0x10EC, device 0x8139. */
    uint32_t d0 = ((uint32_t)0x8139u << 16) | 0x10ECu;
    CHECK(pci_vendor_of(d0) == 0x10ECu, "vendor id is the low 16 bits");
    CHECK(pci_device_of(d0) == 0x8139u, "device id is the high 16 bits");

    /* Absent function reads all-ones. */
    CHECK(pci_vendor_of(0xFFFFFFFFu) == PCI_VENDOR_NONE, "absent function -> vendor 0xFFFF");

    /* Header type is byte 2 of the 0x0C dword; bit 7 flags multifunction. */
    uint32_t dc_single = (uint32_t)0x00u << 16;   /* header type 0x00 */
    uint32_t dc_multi  = (uint32_t)0x80u << 16;   /* header type 0x80 */
    CHECK(pci_header_type_of(dc_single) == 0x00u, "header type extracted from byte 2");
    CHECK(pci_header_type_of(dc_multi) == 0x80u, "multifunction header type extracted");
    CHECK(!pci_is_multifunction(dc_single), "single-function device detected");
    CHECK(pci_is_multifunction(dc_multi), "multifunction bit (7) detected");
}

static void test_bar_decode(void)
{
    printf("\n-- BAR decoding (I/O vs memory) --\n");

    /* An I/O BAR has bit 0 set; base masks the low two bits. QEMU commonly maps
     * the RTL8139 I/O BAR at 0xC000 -> BAR reads 0xC001. */
    uint32_t io_bar = 0xC001u;
    CHECK(pci_bar_is_io(io_bar), "I/O BAR: bit 0 set");
    CHECK(pci_bar_io_base(io_bar) == 0xC000u, "I/O BAR base masks the low two bits");

    /* A memory BAR has bit 0 clear; base masks the low four bits. */
    uint32_t mem_bar = 0xFEBC0000u;   /* bit 0 clear */
    CHECK(!pci_bar_is_io(mem_bar), "memory BAR: bit 0 clear");
    CHECK(pci_bar_mem_base(mem_bar) == 0xFEBC0000u, "memory BAR base masks the low four bits");

    /* A memory BAR carrying type/prefetch bits still decodes its base. */
    uint32_t mem_bar_type = 0xFE00000Cu;  /* bits 3:1 = type/prefetch */
    CHECK(!pci_bar_is_io(mem_bar_type), "memory BAR with type bits still not I/O");
    CHECK(pci_bar_mem_base(mem_bar_type) == 0xFE000000u, "memory BAR base ignores type/prefetch bits");

    /* xHCI BAR0 is MMIO of either width, and the driver must bind both.
     * QEMU's qemu-xhci: 64-bit BAR (type bits [2:1]==10, low nibble 0x4). */
    uint32_t bar64_lo = 0xFE9C0004u, bar64_hi = 0x00000000u;
    CHECK(pci_bar_is_mem(bar64_lo), "64-bit xHCI BAR is an MMIO BAR");
    CHECK(pci_bar_is_mem64(bar64_lo), "QEMU 64-bit BAR: type bits 0x4");
    CHECK(pci_bar_mem_base_any(bar64_lo, bar64_hi) == 0xFE9C0000u,
          "64-bit BAR base combines lo&~0xF with hi<<32");

    /* VirtualBox's xHCI: 32-bit MMIO BAR (type bits [2:1]==00). The high dword is
     * NOT a BAR — mem_base_any must ignore it and keep the base <4 GiB. */
    uint32_t bar32 = 0xF0200000u;      /* bit0 clear, type bits 00 */
    CHECK(pci_bar_is_mem(bar32), "32-bit xHCI BAR is an MMIO BAR");
    CHECK(!pci_bar_is_mem64(bar32), "VirtualBox 32-bit BAR: type bits not 0x4");
    CHECK(pci_bar_mem_base_any(bar32, 0xDEADBEEFu) == 0xF0200000u,
          "32-bit BAR base ignores the next dword, stays <4GiB");
}

int main(void)
{
    test_config_address();
    test_field_extraction();
    test_bar_decode();

    printf("\n=== %d/%d tests passed ===\n", tests_run - tests_failed, tests_run);
    return tests_failed == 0 ? 0 : 1;
}
