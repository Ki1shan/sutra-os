/*
 * tests/kernel/test_rtl8139.c — host unit tests for the pure RTL8139 logic.
 *
 * rtl8139.h's RX-header decode and ring/CAPR advance arithmetic is the part most
 * easily gotten wrong, and it is hardware-independent, so it is exercised here on
 * the host with hand-computed cases — including the ring wrap. The port-I/O + DMA
 * mechanism in rtl8139.c is proven in QEMU by net_selftest() + net_test.py.
 * Build/run:
 *   gcc -Wall -Wextra -Ikernel/include -o /tmp/test_rtl8139 tests/kernel/test_rtl8139.c
 *   /tmp/test_rtl8139
 */

#include <stdio.h>
#include <stdint.h>
#include "../../kernel/drivers/rtl8139.h"

static int tests_run = 0;
static int tests_failed = 0;

#define CHECK(cond, msg) do { \
    tests_run++; \
    if (!(cond)) { tests_failed++; printf("FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); } \
    else { printf("PASS: %s\n", msg); } \
} while (0)

static void test_rx_header(void)
{
    printf("\n-- RX header decode (little-endian status + length) --\n");

    /* status=0x0001 (ROK), length=0x0040 (64), little-endian in the ring. */
    uint8_t hdr[4] = { 0x01, 0x00, 0x40, 0x00 };
    CHECK(rtl8139_rx_status(hdr) == 0x0001u, "status is the first LE 16-bit word");
    CHECK(rtl8139_rx_length(hdr) == 0x0040u, "length is the second LE 16-bit word");
    CHECK(rtl8139_rx_ok(rtl8139_rx_status(hdr)), "ROK bit (0) recognised as OK");

    uint8_t hdr_bad[4] = { 0x00, 0x00, 0x40, 0x00 };  /* ROK clear */
    CHECK(!rtl8139_rx_ok(rtl8139_rx_status(hdr_bad)), "cleared ROK bit recognised as not-OK");

    /* A larger length spanning both bytes. */
    uint8_t hdr2[4] = { 0x02, 0x00, 0xF2, 0x05 };  /* length 0x05F2 = 1522 */
    CHECK(rtl8139_rx_length(hdr2) == 1522u, "multi-byte length decodes correctly");
}

static void test_rx_advance(void)
{
    printf("\n-- RX ring read-pointer advance (dword-aligned, wrapping) --\n");

    /* From offset 0, a 64-byte packet: 0 + 64 + 4 = 68, already dword-aligned. */
    CHECK(rtl8139_rx_advance(0, 64) == 68u, "advance = offset + length + 4, dword-aligned");

    /* Non-dword-aligned length rounds up: 0 + 65 + 4 = 69 -> 72. */
    CHECK(rtl8139_rx_advance(0, 65) == 72u, "advance rounds up to the next dword");

    /* 0 + 66 + 4 = 70 -> 72; 0 + 67 + 4 = 71 -> 72; 0 + 68 + 4 = 72 -> 72. */
    CHECK(rtl8139_rx_advance(0, 66) == 72u, "round-up case 66");
    CHECK(rtl8139_rx_advance(0, 67) == 72u, "round-up case 67");
    CHECK(rtl8139_rx_advance(0, 68) == 72u, "already-aligned case 68");

    /* Advancing from a mid-ring offset. */
    CHECK(rtl8139_rx_advance(100, 60) == 164u, "advance from a non-zero offset");

    /* Wrap: near the end of the 8192-byte ring, the pointer wraps modulo len.
     * offset 8180, length 60 -> 8180 + 60 + 4 = 8244 -> wraps to 8244-8192 = 52. */
    CHECK(rtl8139_rx_advance(8180, 60) == 52u, "read pointer wraps modulo the ring length");

    /* Exactly hitting the end wraps to 0: offset 8188, length 0 -> 8188+0+4=8192 -> 0. */
    CHECK(rtl8139_rx_advance(8188, 0) == 0u, "landing exactly on the ring end wraps to 0");
}

static void test_capr(void)
{
    printf("\n-- CAPR write value (16 bytes behind the read pointer) --\n");

    CHECK(rtl8139_capr(0x100) == (uint16_t)(0x100 - 0x10), "CAPR trails the read pointer by 0x10");

    /* The subtraction wraps the 16-bit register when offset < 0x10. */
    CHECK(rtl8139_capr(0x04) == 0xFFF4u, "CAPR wraps the 16-bit register for a small offset");
    CHECK(rtl8139_capr(0x00) == 0xFFF0u, "CAPR for offset 0 is 0xFFF0 (== reset default)");
}

int main(void)
{
    test_rx_header();
    test_rx_advance();
    test_capr();

    printf("\n=== %d/%d tests passed ===\n", tests_run - tests_failed, tests_run);
    return tests_failed == 0 ? 0 : 1;
}
