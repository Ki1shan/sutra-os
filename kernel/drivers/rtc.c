/*
 * kernel/drivers/rtc.c
 *
 * See rtc.h. MC146818 CMOS RTC access via the index/data port pair. This is
 * fixed, well-documented PC hardware behavior (same confidence class as pic.c's
 * 8259 sequence and serial.c's UART init), not a moving spec.
 *
 * The one subtlety worth stating: the RTC updates its time registers ~once a
 * second, and a read straddling that update can latch an inconsistent value
 * (e.g. minute rolled over but second didn't). The canonical guard, used here,
 * is to wait for the update-in-progress flag (status register A bit 7) to be
 * clear, take a full snapshot, then re-snapshot and repeat until two consecutive
 * snapshots agree. Every wait is bounded by a guard counter so an absent or
 * wedged RTC returns an error instead of hanging the boot.
 */

#include "rtc.h"
#include "../arch/x86_64/cpu/io.h"
#include <stdint.h>

#define CMOS_INDEX 0x70
#define CMOS_DATA  0x71

#define RTC_SECOND   0x00
#define RTC_MINUTE   0x02
#define RTC_HOUR     0x04
#define RTC_DAY      0x07
#define RTC_MONTH    0x08
#define RTC_YEAR     0x09
#define RTC_STATUS_A 0x0A
#define RTC_STATUS_B 0x0B

#define RTC_A_UPDATE_IN_PROGRESS 0x80
#define RTC_B_BINARY 0x04 /* set => registers are binary; clear => BCD          */
#define RTC_B_24H    0x02 /* set => 24-hour mode; clear => 12-hour (PM in hour) */
#define RTC_HOUR_PM  0x80 /* in 12-hour mode, high bit of the hour register = PM*/

#define RTC_READ_GUARD 1000000 /* bounded spin so a dead RTC can't hang boot */

static uint8_t cmos_read(uint8_t reg)
{
    /* Bit 7 of the index port also gates NMI; writing the bare register number
     * (bit 7 clear) leaves NMI enabled, which is the conventional, safe choice. */
    outb(CMOS_INDEX, reg);
    return inb(CMOS_DATA);
}

static int rtc_update_in_progress(void)
{
    return cmos_read(RTC_STATUS_A) & RTC_A_UPDATE_IN_PROGRESS;
}

int rtc_read(struct rtc_time *out)
{
    int guard = RTC_READ_GUARD;

    while (rtc_update_in_progress()) {
        if (--guard == 0) {
            return -1;
        }
    }

    uint8_t sec  = cmos_read(RTC_SECOND);
    uint8_t min  = cmos_read(RTC_MINUTE);
    uint8_t hour = cmos_read(RTC_HOUR);
    uint8_t day  = cmos_read(RTC_DAY);
    uint8_t mon  = cmos_read(RTC_MONTH);
    uint8_t yr   = cmos_read(RTC_YEAR);

    /* Re-snapshot until two consecutive reads agree — the only reliable way to
     * avoid latching a half-updated time. Bounded by the same guard. */
    for (;;) {
        uint8_t p_sec = sec, p_min = min, p_hour = hour;
        uint8_t p_day = day, p_mon = mon, p_yr = yr;

        while (rtc_update_in_progress()) {
            if (--guard == 0) {
                return -1;
            }
        }

        sec  = cmos_read(RTC_SECOND);
        min  = cmos_read(RTC_MINUTE);
        hour = cmos_read(RTC_HOUR);
        day  = cmos_read(RTC_DAY);
        mon  = cmos_read(RTC_MONTH);
        yr   = cmos_read(RTC_YEAR);

        if (sec == p_sec && min == p_min && hour == p_hour &&
            day == p_day && mon == p_mon && yr == p_yr) {
            break;
        }
        if (--guard == 0) {
            return -1;
        }
    }

    uint8_t regB = cmos_read(RTC_STATUS_B);

    /* Capture the 12-hour PM bit before any BCD decode strips the high nibble. */
    int pm = (!(regB & RTC_B_24H)) && (hour & RTC_HOUR_PM);

    if (!(regB & RTC_B_BINARY)) {
        sec  = rtc_bcd_to_bin(sec);
        min  = rtc_bcd_to_bin(min);
        hour = rtc_bcd_to_bin((uint8_t)(hour & 0x7F)); /* mask PM bit before decode */
        day  = rtc_bcd_to_bin(day);
        mon  = rtc_bcd_to_bin(mon);
        yr   = rtc_bcd_to_bin(yr);
    } else {
        hour = (uint8_t)(hour & 0x7F);
    }

    if (!(regB & RTC_B_24H)) {
        /* 12h -> 24h: 12AM (register shows 12) becomes 0; PM adds 12 except
         * 12PM, which after the above is 0 and +12 gives the correct 12. */
        if (hour == 12) {
            hour = 0;
        }
        if (pm) {
            hour = (uint8_t)(hour + 12);
        }
    }

    out->second = sec;
    out->minute = min;
    out->hour   = hour;
    out->day    = day;
    out->month  = mon;
    out->year   = (uint16_t)(2000 + yr); /* no reliable CMOS century register; assume 20xx */
    return 0;
}
