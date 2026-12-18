/*
 * tests/kernel/test_devices.c — v0.5 G-A pure-logic host tests.
 *
 * Covers the hardware-independent helpers the device foundation exposes in its
 * headers, following this project's established split (cf. test_vmm.c against
 * vmm.h, test_gdt.c against gdt.h): host-test the pure math in the .h; leave the
 * privileged port I/O (the actual RTC/PIC/PIT accesses in rtc.c / pic.c /
 * timer.c) to be proven in real QEMU by device_selftest(). This suite therefore
 * links NO kernel .c file — everything under test is a `static inline` in a
 * header, so there is no hardware dependency to stub or fake (rule 3: a real
 * test of real logic, not a vacuous one).
 *
 *   - rtc_bcd_to_bin (rtc.h): CMOS BCD nibble decode.
 *   - timer_ticks_to_ms (timer.h): PIT tick -> milliseconds, incl. the divide
 *     guard and a realistic large-uptime value (no u64 overflow).
 */

#include "../../kernel/drivers/rtc.h"
#include "../../kernel/arch/x86_64/cpu/lapic.h"
#include "../../kernel/arch/x86_64/cpu/timer.h"
#include <stdio.h>

static int tests_run = 0;
static int tests_failed = 0;

#define CHECK(cond, msg) do {                         \
    tests_run++;                                      \
    if (!(cond)) {                                    \
        tests_failed++;                               \
        printf("FAIL: %s\n", msg);                    \
    }                                                 \
} while (0)

int main(void)
{
    /* --- CMOS BCD decode: low nibble = ones, high nibble = tens --- */
    CHECK(rtc_bcd_to_bin(0x00) == 0,  "bcd 0x00 -> 0");
    CHECK(rtc_bcd_to_bin(0x09) == 9,  "bcd 0x09 -> 9");
    CHECK(rtc_bcd_to_bin(0x10) == 10, "bcd 0x10 -> 10");
    CHECK(rtc_bcd_to_bin(0x23) == 23, "bcd 0x23 -> 23 (a plausible hour)");
    CHECK(rtc_bcd_to_bin(0x42) == 42, "bcd 0x42 -> 42");
    CHECK(rtc_bcd_to_bin(0x59) == 59, "bcd 0x59 -> 59 (max seconds/minutes)");
    CHECK(rtc_bcd_to_bin(0x99) == 99, "bcd 0x99 -> 99 (max 2-digit year)");

    /* --- PIT tick -> ms. At 100 Hz, 1 tick = 10 ms. --- */
    CHECK(timer_ticks_to_ms(0, 100) == 0,        "0 ticks -> 0 ms");
    CHECK(timer_ticks_to_ms(1, 100) == 10,       "1 tick @100Hz -> 10 ms");
    CHECK(timer_ticks_to_ms(100, 100) == 1000,   "100 ticks @100Hz -> 1000 ms");
    CHECK(timer_ticks_to_ms(2928, 100) == 29280, "2928 ticks @100Hz -> 29280 ms (v0.4's tick count)");
    CHECK(timer_ticks_to_ms(1000, 1000) == 1000, "1000 ticks @1000Hz -> 1000 ms");
    CHECK(timer_ticks_to_ms(1, 1) == 1000,       "1 tick @1Hz -> 1000 ms");
    CHECK(timer_aggregate_frequency_hz(1000u, 1u) == 1000u,
          "single-CPU timer rate is unchanged");
    CHECK(timer_aggregate_frequency_hz(1000u, 4u) == 4000u,
          "four per-CPU timer streams produce an aggregate 4 kHz time base");
    CHECK(timer_aggregate_frequency_hz(UINT32_MAX, 2u) == 0u,
          "aggregate timer rate overflow is rejected");

    /* --- hz==0 must be guarded, not a divide-by-zero --- */
    CHECK(timer_ticks_to_ms(1234, 0) == 0, "hz=0 guard -> 0 (no divide-by-zero)");

    /* --- realistic large uptime: one hour of 100 Hz ticks, no u64 overflow --- */
    CHECK(timer_ticks_to_ms(360000, 100) == 3600000, "1 hour of ticks -> 3,600,000 ms");

    /* --- Calibrated LAPIC source count: divided ticks -> requested Hz. --- */
    CHECK(lapic_timer_count_for_rate(6250000u, 1000u) == 6250u,
          "6.25 MHz divided LAPIC rate -> 1 kHz initial count");
    CHECK(lapic_timer_count_for_rate(6250000u, 100u) == 62500u,
          "6.25 MHz divided LAPIC rate -> 100 Hz initial count");
    CHECK(lapic_timer_count_for_rate(0u, 1000u) == 0u,
          "zero measured LAPIC rate is rejected");
    CHECK(lapic_timer_count_for_rate(6250000u, 0u) == 0u,
          "zero requested LAPIC frequency is rejected");
    CHECK(lapic_timer_count_for_rate(999u, 1000u) == 0u,
          "unsupported LAPIC frequency is rejected");

    if (tests_failed == 0) {
        printf("test_devices: %d/%d checks passed\n", tests_run, tests_run);
        return 0;
    }
    printf("test_devices: %d/%d checks FAILED\n", tests_failed, tests_run);
    return 1;
}
