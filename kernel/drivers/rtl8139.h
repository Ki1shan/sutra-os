/*
 * kernel/drivers/rtl8139.h — v0.5 G-F Realtek RTL8139 NIC driver.
 *
 * A minimal, fully POLLED driver for the RTL8139 (PCI 10EC:8139) — the NIC
 * chosen in ADR-0018 for its I/O-port register bank (no MMIO mapping needed),
 * its single linear RX ring, and its status as the best-documented card for OS
 * bring-up. Like the ATA driver (ADR-0014) it takes no interrupt: the boot self-
 * test runs with interrupts masked, so reception is polled off the RX ring and
 * transmission polls the per-descriptor status. Deferring IRQ-driven operation
 * is the rule-5 choice; a real IRQ path is later work.
 *
 * Same split as ata.h: the hardware-INDEPENDENT logic — the RX packet-header
 * decode and the ring read-pointer / CAPR advance arithmetic (the part that is
 * fiddly and easy to get wrong) — is `static inline` HERE and host-tested in
 * tests/kernel/test_rtl8139.c with no port I/O and no DMA (rule 3). The
 * privileged mechanism (reset, MAC read, RX poll, TX) in rtl8139.c is proven
 * only in real QEMU by net_selftest(), cross-checked out-of-band by a pcap of
 * the virtual wire (tests/integration/net_test.py).
 */

#ifndef BUDDY_RTL8139_H
#define BUDDY_RTL8139_H

#include <stdint.h>

/* PCI identity. */
#define RTL8139_VENDOR 0x10ECu
#define RTL8139_DEVICE 0x8139u

/* Register offsets from the I/O BAR base. */
#define RTL_IDR0     0x00  /* MAC address, 6 bytes IDR0..IDR5           */
#define RTL_MAR0     0x08  /* multicast filter, 8 bytes                 */
#define RTL_TSD0     0x10  /* transmit status of descriptor 0 (0x10..0x1C) */
#define RTL_TSAD0    0x20  /* transmit start address of descriptor 0 (0x20..0x2C) */
#define RTL_RBSTART  0x30  /* receive (RX ring) buffer start, physical  */
#define RTL_CMD      0x37  /* command register (8-bit)                  */
#define RTL_CAPR     0x38  /* current address of packet read (16-bit)   */
#define RTL_CBR      0x3A  /* current buffer address (16-bit)           */
#define RTL_IMR      0x3C  /* interrupt mask (16-bit)                   */
#define RTL_ISR      0x3E  /* interrupt status (16-bit)                 */
#define RTL_TCR      0x40  /* transmit configuration (32-bit)           */
#define RTL_RCR      0x44  /* receive configuration (32-bit)            */
#define RTL_CONFIG1  0x52  /* config register 1 (8-bit)                 */

/* CMD (0x37) bits. */
#define RTL_CMD_RXBUFE (1u << 0)  /* RX buffer empty (no packet) */
#define RTL_CMD_TE     (1u << 2)  /* transmitter enable          */
#define RTL_CMD_RE     (1u << 3)  /* receiver enable             */
#define RTL_CMD_RST    (1u << 4)  /* software reset              */

/* ISR (0x3E) bits we care about. */
#define RTL_ISR_ROK    (1u << 0)  /* receive OK  */
#define RTL_ISR_TOK    (1u << 2)  /* transmit OK */

/* TSD (0x10..) bits. Low 13 bits are the byte count to send; OWN clears while
 * the card owns the buffer and sets when the buffer is empty again; TOK sets
 * when the frame has been fully transmitted. */
#define RTL_TSD_OWN    (1u << 13)
#define RTL_TSD_TUN    (1u << 14)
#define RTL_TSD_TOK    (1u << 15)

/*
 * RCR (0x44): accept broadcast (AB) + multicast (AM) + physical-match (APM) +
 * all-promiscuous (AAP), WRAP the RX ring (so a packet near the end spills into
 * the overrun slack rather than being split), max DMA burst unlimited, no RX
 * FIFO threshold. RBLEN stays 00 => an 8 KiB + 16 ring.
 */
#define RTL_RCR_AAP    (1u << 0)
#define RTL_RCR_APM    (1u << 1)
#define RTL_RCR_AM     (1u << 2)
#define RTL_RCR_AB     (1u << 3)
#define RTL_RCR_WRAP   (1u << 7)
#define RTL_RCR_MXDMA_UNLIMITED (7u << 8)
#define RTL_RCR_RXFTH_NONE      (7u << 13)
#define RTL_RCR_CONFIG (RTL_RCR_AAP | RTL_RCR_APM | RTL_RCR_AM | RTL_RCR_AB \
                        | RTL_RCR_WRAP | RTL_RCR_MXDMA_UNLIMITED | RTL_RCR_RXFTH_NONE)

/* DMA buffer geometry (see ADR-0018). RX ring = 8 KiB usable; with WRAP the card
 * can overrun ~1.5 KiB past the end, so back it with 3 contiguous pages (12 KiB,
 * ample slack). TX = 4 descriptors, one 2 KiB slot each, 2 contiguous pages. */
#define RTL8139_RX_BUFFER_LEN 8192u  /* RCR RBLEN=00 */
#define RTL8139_RX_DMA_PAGES  3u
#define RTL8139_TX_NUM_DESC   4u
#define RTL8139_TX_SLOT_SIZE  2048u
#define RTL8139_TX_DMA_PAGES  2u

/* ---- pure logic (host-tested, no I/O) ------------------------------------- */

/* The 4-byte RX header the card prepends to each packet in the ring is stored
 * little-endian (host order on x86): 16-bit status, then 16-bit length. The
 * length INCLUDES the 4-byte Ethernet CRC and EXCLUDES this header. */
static inline uint16_t rtl8139_rd16le(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}
static inline uint16_t rtl8139_rx_status(const uint8_t *hdr) { return rtl8139_rd16le(hdr); }
static inline uint16_t rtl8139_rx_length(const uint8_t *hdr) { return rtl8139_rd16le(hdr + 2); }
static inline int      rtl8139_rx_ok(uint16_t status)        { return (status & 0x0001u) != 0; }

/*
 * Advance the ring read offset past one packet: step over the 4-byte header and
 * the packet's `length` bytes, round up to the next dword, wrap modulo the ring
 * length. Pure — this is the arithmetic most easily gotten wrong, so it is
 * host-tested against hand-computed cases including the wrap.
 */
static inline uint16_t rtl8139_rx_advance(uint16_t offset, uint16_t length)
{
    uint32_t next = (uint32_t)offset + (uint32_t)length + 4u;
    next = (next + 3u) & ~3u;          /* dword-align */
    next %= RTL8139_RX_BUFFER_LEN;     /* wrap */
    return (uint16_t)next;
}

/* CAPR must be written 16 bytes behind the true read pointer (a hardware quirk);
 * the subtraction is intentionally allowed to wrap the 16-bit register. */
static inline uint16_t rtl8139_capr(uint16_t offset)
{
    return (uint16_t)(offset - 0x10u);
}

/* ---- mechanism (rtl8139.c, QEMU-only — real port I/O + DMA) --------------- */

/*
 * Find, reset and initialise the first RTL8139 on the PCI bus: enable I/O +
 * bus-master, power on, software-reset, allocate the contiguous RX ring and TX
 * slots, program RBSTART/RCR, and enable RX+TX. Returns 0 on success, -1 if no
 * RTL8139 is present (caller SKIPs networking), -2 if the DMA buffers could not
 * be allocated, -3 if the reset never completed. Must run after pmm_init and the
 * HHDM offset are set (it dereferences DMA buffers through their HHDM alias).
 */
int rtl8139_init(void);

/* 1 if rtl8139_init() succeeded and the card is usable, else 0. */
int rtl8139_present(void);
int rtl8139_is_pcnet(void);

/* Copy the card's 6-byte MAC (read from IDR0..5) into out[6]. */
void rtl8139_get_mac(uint8_t out[6]);

/*
 * Transmit one frame (len bytes, the driver pads to the 60-byte minimum and the
 * card appends the CRC) via the next TX descriptor, polling its status to
 * completion. Returns 0 on transmit-OK, -1 on timeout or if the card is absent
 * or the frame is too large for a TX slot.
 */
int rtl8139_transmit(const void *frame, uint16_t len);

/*
 * Poll the RX ring once. If a packet is waiting, copy up to `cap` bytes of it
 * (the Ethernet frame without the trailing CRC) into buf, set *out_len to the
 * frame length, advance the ring, and return 1. Returns 0 if the ring is empty,
 * -1 on a hardware-flagged bad packet or if the card is absent.
 */
int rtl8139_poll_receive(uint8_t *buf, uint16_t cap, uint16_t *out_len);

#endif /* BUDDY_RTL8139_H */
