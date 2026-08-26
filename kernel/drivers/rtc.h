/*
 * kernel/drivers/rtc.h
 *
 * Minimal MC146818-compatible CMOS Real-Time Clock reader (v0.5 G-A). The RTC
 * lives behind the CMOS index/data port pair (0x70/0x71) and provides wall-clock
 * date/time — the "timer" milestone's wall-clock half (the PIT in timer.c is the
 * monotonic-tick half). Polled, no IRQ line (the RTC's periodic-interrupt IRQ8
 * is not used here — v0.5 has no consumer for it, and unmasking an IRQ with no
 * handler is the exact hazard pic.h warns against).
 *
 * The one piece of pure, hardware-independent logic — BCD nibble decode — lives
 * inline here so tests/kernel/test_devices.c can exercise it on the host without
 * touching any port, matching this project's established "host-test the math in
 * the .h, QEMU-test the hardware in the .c" split (cf. vmm.h, gdt.h).
 */

#ifndef BUDDY_RTC_H
#define BUDDY_RTC_H

#include <stdint.h>

struct rtc_time {
    uint16_t year;   /* full year, e.g. 2026 — century assumed 20xx; see rtc.c */
    uint8_t  month;  /* 1-12 */
    uint8_t  day;    /* 1-31 */
    uint8_t  hour;   /* 0-23 (always normalized to 24-hour) */
    uint8_t  minute; /* 0-59 */
    uint8_t  second; /* 0-59 */
};

/*
 * Pure BCD->binary nibble decode, host-tested. A CMOS register in BCD mode
 * stores decimal 42 as byte 0x42: the low nibble is the ones digit, the high
 * nibble the tens. (Values 0x00-0x99 with valid decimal nibbles only — the RTC
 * never presents anything else in the fields we read.)
 */
static inline uint8_t rtc_bcd_to_bin(uint8_t bcd)
{
    return (uint8_t)((bcd & 0x0F) + ((bcd >> 4) * 10));
}

/*
 * Reads the current wall-clock from the CMOS RTC into *out, handling the
 * update-in-progress flag (reads a stable, non-mid-update snapshot) and decoding
 * BCD-vs-binary and 12h-vs-24h per status register B. Returns 0 on success, or
 * -1 if the RTC never presented a stable reading within a bounded number of
 * attempts (so a wedged/absent RTC cannot hang boot). Polled; safe to call with
 * interrupts masked.
 */
int rtc_read(struct rtc_time *out);

#endif /* BUDDY_RTC_H */
