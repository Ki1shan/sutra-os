/*
 * kernel/drivers/rtl8139.c — v0.5 G-F RTL8139 mechanism (port I/O + DMA).
 *
 * The privileged half of the RTL8139 driver: PCI discovery, reset, MAC read,
 * polled transmit over the 4 TX descriptors, and polled receive off the linear
 * RX ring. Every non-trivial bit of arithmetic it relies on (the RX header
 * decode, the ring/CAPR advance) is the host-tested pure logic in rtl8139.h;
 * this file only issues inl/outl and moves bytes to/from the DMA buffers. It is
 * proven in real QEMU by net_selftest() and cross-checked out-of-band by a pcap
 * of the virtual wire (tests/integration/net_test.py).
 *
 * DMA discipline (see ADR-0018): the card bus-masters into PHYSICALLY contiguous
 * buffers obtained from physical_pages_alloc_contiguous(); the card is programmed
 * with the PHYSICAL base, but this code dereferences the buffers through their
 * HHDM alias (pmm_phys_to_virt) — the same physical/virtual split thread.c and
 * fat.c already observe. Byte movement uses volatile byte loops (rtl_copy /
 * rtl_zero), never a lowerable array copy, preserving the nm-clean discipline
 * (no implicit memcpy/memset).
 *
 * Fully polled, safe with interrupts masked (the boot self-test window). Every
 * wait is bounded so an absent/wedged card returns an error instead of hanging.
 */

#include "rtl8139.h"
#include "pcnet.h"
#include "pci.h"
#include "serial.h"
#include "../arch/x86_64/cpu/io.h"
#include "../mm/pmm.h"

/* Ethernet minimum on-wire frame (excl. CRC); the card does not pad runts, so
 * the driver does. Kept local so the driver does not depend on the net layer. */
#define RTL8139_MIN_TX 60u

static struct pci_device g_dev;
static int      g_present   = 0;
static int      g_backend   = 0; /* 1=RTL8139, 2=PCnet */
static uint16_t g_iobase    = 0;
static uint8_t *g_rx        = 0;   /* HHDM virt of the RX ring base   */
static uint16_t g_rx_offset = 0;   /* ring read pointer, 0..ring-1    */
static uint8_t *g_tx[RTL8139_TX_NUM_DESC];    /* HHDM virt of each slot */
static uint32_t g_tx_phys[RTL8139_TX_NUM_DESC];
static unsigned g_tx_cur    = 0;

/* nm-clean byte movement (volatile so -O2 emits no memcpy/memset). */
static void rtl_copy(void *dst, const void *src, uint32_t n)
{
    volatile uint8_t       *d = (volatile uint8_t *)dst;
    const volatile uint8_t *s = (const volatile uint8_t *)src;
    for (uint32_t i = 0; i < n; i++) {
        d[i] = s[i];
    }
}
static void rtl_zero(void *dst, uint32_t n)
{
    volatile uint8_t *d = (volatile uint8_t *)dst;
    for (uint32_t i = 0; i < n; i++) {
        d[i] = 0;
    }
}

/* Register access relative to the I/O BAR base. */
static inline void     rtl_out8 (uint8_t reg, uint8_t v)  { outb((uint16_t)(g_iobase + reg), v); }
static inline uint8_t  rtl_in8  (uint8_t reg)             { return inb((uint16_t)(g_iobase + reg)); }
static inline void     rtl_out16(uint8_t reg, uint16_t v) { outw((uint16_t)(g_iobase + reg), v); }
static inline void     rtl_out32(uint8_t reg, uint32_t v) { outl((uint16_t)(g_iobase + reg), v); }
static inline uint32_t rtl_in32 (uint8_t reg)             { return inl((uint16_t)(g_iobase + reg)); }

int rtl8139_init(void)
{
    g_present = 0;
    g_backend = 0;
    g_present   = 0;
    g_rx_offset = 0;
    g_tx_cur    = 0;

    if (!pci_find_device(RTL8139_VENDOR, RTL8139_DEVICE, &g_dev)) {
        int pc_rc = pcnet_init();
        if (pc_rc == 0) {
            g_backend = 2;
            g_present = 1;
        }
        return pc_rc; /* PCnet is the VirtualBox-compatible backend */
    }
    serial_write("[net] PCI discovered 10EC:8139 RTL8139\n");
    pci_enable_bus_master_io(&g_dev);

    /* BAR0 is the RTL8139's I/O register bank. */
    if (!pci_bar_is_io(g_dev.bar[0])) {
        return -1;
    }
    g_iobase = pci_bar_io_base(g_dev.bar[0]);

    /* Contiguous DMA buffers for the RX ring and the TX slots. */
    void *rx_phys = physical_pages_alloc_contiguous(RTL8139_RX_DMA_PAGES);
    if (rx_phys == 0) {
        return -2;
    }
    void *tx_phys = physical_pages_alloc_contiguous(RTL8139_TX_DMA_PAGES);
    if (tx_phys == 0) {
        return -2;
    }
    g_rx = (uint8_t *)pmm_phys_to_virt((uint64_t)(uintptr_t)rx_phys);
    rtl_zero(g_rx, RTL8139_RX_DMA_PAGES * 4096u);

    uint32_t tx_base_phys = (uint32_t)(uintptr_t)tx_phys;
    uint8_t *tx_base_virt = (uint8_t *)pmm_phys_to_virt((uint64_t)(uintptr_t)tx_phys);
    for (unsigned i = 0; i < RTL8139_TX_NUM_DESC; i++) {
        g_tx_phys[i] = tx_base_phys + i * RTL8139_TX_SLOT_SIZE;
        g_tx[i]      = tx_base_virt + i * RTL8139_TX_SLOT_SIZE;
    }

    /* Power on the card. */
    rtl_out8(RTL_CONFIG1, 0x00);

    /* Software reset; poll (bounded) until the RST bit self-clears. */
    rtl_out8(RTL_CMD, (uint8_t)RTL_CMD_RST);
    int reset_ok = 0;
    for (uint32_t i = 0; i < 1000000u; i++) {
        if ((rtl_in8(RTL_CMD) & RTL_CMD_RST) == 0) {
            reset_ok = 1;
            break;
        }
        io_wait();
    }
    if (!reset_ok) {
        return -3;
    }

    /* Program the RX ring base (physical, 32-bit — the PMM only tracks <4GiB so
     * this cast never truncates). Mask interrupts (we poll), clear latched
     * status, set the receive configuration, seed CAPR, enable RX + TX. */
    rtl_out32(RTL_RBSTART, (uint32_t)(uintptr_t)rx_phys);
    rtl_out16(RTL_IMR, 0x0000);
    rtl_out16(RTL_ISR, 0xFFFF);
    rtl_out32(RTL_RCR, RTL_RCR_CONFIG);
    g_rx_offset = 0;
    rtl_out16(RTL_CAPR, rtl8139_capr(g_rx_offset));
    rtl_out8(RTL_CMD, (uint8_t)(RTL_CMD_RE | RTL_CMD_TE));

    g_present = 1;
    g_backend = 1;
    return 0;
}

int rtl8139_present(void)
{
    if (g_backend == 2) return pcnet_present();
    return g_present;
}

int rtl8139_is_pcnet(void) { return g_backend == 2; }

void rtl8139_get_mac(uint8_t out[6])
{
    if (g_backend == 2) { pcnet_get_mac(out); return; }
    for (uint8_t i = 0; i < 6; i++) {
        out[i] = rtl_in8((uint8_t)(RTL_IDR0 + i));
    }
}

int rtl8139_transmit(const void *frame, uint16_t len)
{
    if (g_backend == 2) return pcnet_transmit(frame, len);
    if (!g_present) {
        return -1;
    }
    if (len > RTL8139_TX_SLOT_SIZE) {
        return -1;   /* larger than a TX slot */
    }

    uint16_t txlen = len;
    if (txlen < RTL8139_MIN_TX) {
        txlen = RTL8139_MIN_TX;   /* pad runt frames to the 60-byte minimum */
    }

    unsigned slot = g_tx_cur;
    rtl_copy(g_tx[slot], frame, len);
    for (uint16_t i = len; i < txlen; i++) {
        g_tx[slot][i] = 0;        /* zero the pad tail */
    }

    /* Point the descriptor at the slot's physical address, then write the byte
     * count: OWN (bit 13) is 0 in `txlen`, which hands the buffer to the card
     * and starts the DMA. Poll the descriptor's TOK to completion. */
    rtl_out32((uint8_t)(RTL_TSAD0 + slot * 4u), g_tx_phys[slot]);
    rtl_out32((uint8_t)(RTL_TSD0 + slot * 4u), (uint32_t)txlen);

    int tok = 0;
    for (uint32_t i = 0; i < 4000000u; i++) {
        if (rtl_in32((uint8_t)(RTL_TSD0 + slot * 4u)) & RTL_TSD_TOK) {
            tok = 1;
            break;
        }
        io_wait();
    }
    rtl_out16(RTL_ISR, (uint16_t)RTL_ISR_TOK);   /* acknowledge */
    g_tx_cur = (g_tx_cur + 1) % RTL8139_TX_NUM_DESC;
    return tok ? 0 : -1;
}

int rtl8139_poll_receive(uint8_t *buf, uint16_t cap, uint16_t *out_len)
{
    if (g_backend == 2) return pcnet_poll_receive(buf, cap, out_len);
    if (!g_present) {
        return -1;
    }
    if (rtl_in8(RTL_CMD) & RTL_CMD_RXBUFE) {
        return 0;   /* ring empty */
    }

    const uint8_t *hdr    = g_rx + g_rx_offset;
    uint16_t       status = rtl8139_rx_status(hdr);
    uint16_t       length = rtl8139_rx_length(hdr);

    /* 0xFFF0 is the card's "packet still arriving" marker — treat as not-ready. */
    if (length == 0xFFF0u) {
        return 0;
    }
    /* Sanity-bound the length (header + CRC included): a well-formed frame is
     * 64..1518 bytes on the wire including CRC. Anything outside is corrupt. */
    if (length < 8u || length > 1600u) {
        rtl_out16(RTL_ISR, (uint16_t)RTL_ISR_ROK);
        return -1;
    }

    int rc = 1;
    if (rtl8139_rx_ok(status)) {
        uint16_t frame_len = (uint16_t)(length - 4u);   /* drop the 4-byte CRC */
        uint16_t n = frame_len;
        if (n > cap) {
            n = cap;
        }
        rtl_copy(buf, hdr + 4, n);   /* WRAP+slack guarantees a linear copy */
        /* Report what was actually COPIED, not the on-wire frame_len: when
         * frame_len > cap we clamp the copy to n, and telling the caller
         * frame_len would make it parse up to ~82 bytes past its buffer
         * (OOB read into adjacent kernel BSS). PCnet already does this. */
        *out_len = n;
    } else {
        rc = -1;   /* hardware flagged a bad packet; still advance to skip it */
    }

    g_rx_offset = rtl8139_rx_advance(g_rx_offset, length);
    rtl_out16(RTL_CAPR, rtl8139_capr(g_rx_offset));
    rtl_out16(RTL_ISR, (uint16_t)RTL_ISR_ROK);
    return rc;
}
