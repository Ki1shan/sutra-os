/*
 * tests/kernel/test_mbr.c — host tests for the pure MBR partition probe.
 *
 * kernel/fs/mbr.h finds the FAT partition on the combined bootable release disk
 * so the kernel can mount the FS that lives inside a partition (Limine owns
 * LBA0). The scan is pure arithmetic over a 512-byte sector, so it is proven
 * here on the host — no disk, no driver (rule 3). QEMU later proves the mount
 * end-to-end; this suite pins the table parsing + bounds/type rejection.
 */
#include "../../kernel/fs/mbr.h"
#include <stdio.h>
#include <string.h>

static int tests_run = 0;
static int tests_failed = 0;

#define CHECK(cond, msg) do {                         \
    tests_run++;                                      \
    if (!(cond)) {                                    \
        tests_failed++;                               \
        printf("FAIL: %s\n", msg);                    \
    }                                                 \
} while (0)

/* Write a 16-byte primary-partition entry i (0..3) into a 512-byte sector. */
static void set_entry(uint8_t *s, int i, uint8_t type, uint32_t start, uint32_t count)
{
    uint8_t *e = s + 446 + i * 16;
    e[4]  = type;
    e[8]  = (uint8_t)(start);        e[9]  = (uint8_t)(start >> 8);
    e[10] = (uint8_t)(start >> 16);  e[11] = (uint8_t)(start >> 24);
    e[12] = (uint8_t)(count);        e[13] = (uint8_t)(count >> 8);
    e[14] = (uint8_t)(count >> 16);  e[15] = (uint8_t)(count >> 24);
}
static void set_sig(uint8_t *s) { s[510] = 0x55; s[511] = 0xAA; }

int main(void)
{
    const uint32_t DISK = 100000u;   /* sectors */
    uint8_t s[512];
    uint32_t start, count;

    /* no boot signature -> not a partitioned disk */
    memset(s, 0, sizeof(s));
    set_entry(s, 0, 0x0e, 2048, 100);   /* looks valid, but no 0x55AA */
    CHECK(mbr_find_fat_partition(s, DISK, &start, &count) == 0, "missing 0x55AA -> not found");

    /* one valid FAT16-LBA partition -> found with exact extent */
    memset(s, 0, sizeof(s)); set_sig(s);
    set_entry(s, 0, 0x0e, 2048, 4096);
    start = count = 0;
    CHECK(mbr_find_fat_partition(s, DISK, &start, &count) == 1, "valid FAT partition -> found");
    CHECK(start == 2048 && count == 4096, "returns exact start/count");

    /* NULL out-params must not crash */
    CHECK(mbr_find_fat_partition(s, DISK, NULL, NULL) == 1, "NULL out-params tolerated");

    /* start 0 aliases the MBR itself -> rejected */
    memset(s, 0, sizeof(s)); set_sig(s);
    set_entry(s, 0, 0x06, 0, 4096);
    CHECK(mbr_find_fat_partition(s, DISK, &start, &count) == 0, "start LBA 0 -> rejected");

    /* zero-length extent -> rejected */
    memset(s, 0, sizeof(s)); set_sig(s);
    set_entry(s, 0, 0x06, 2048, 0);
    CHECK(mbr_find_fat_partition(s, DISK, &start, &count) == 0, "count 0 -> rejected");

    /* extent running off the end of the disk -> rejected */
    memset(s, 0, sizeof(s)); set_sig(s);
    set_entry(s, 0, 0x06, DISK - 10, 100);
    CHECK(mbr_find_fat_partition(s, DISK, &start, &count) == 0, "extent past disk end -> rejected");

    /* start beyond the disk -> rejected */
    memset(s, 0, sizeof(s)); set_sig(s);
    set_entry(s, 0, 0x06, DISK + 5, 10);
    CHECK(mbr_find_fat_partition(s, DISK, &start, &count) == 0, "start past disk -> rejected");

    /* non-FAT type (0x83 Linux) -> skipped */
    memset(s, 0, sizeof(s)); set_sig(s);
    set_entry(s, 0, 0x83, 2048, 4096);
    CHECK(mbr_find_fat_partition(s, DISK, &start, &count) == 0, "non-FAT type -> skipped");

    /* a Linux entry first, a FAT entry second -> the FAT one is found */
    memset(s, 0, sizeof(s)); set_sig(s);
    set_entry(s, 0, 0x83, 100, 900);
    set_entry(s, 1, 0x0c, 2048, 50000);
    start = count = 0;
    CHECK(mbr_find_fat_partition(s, DISK, &start, &count) == 1, "scans past a non-FAT entry");
    CHECK(start == 2048 && count == 50000, "finds the FAT entry's extent");

    /* every FAT type we accept is recognized */
    uint8_t types[] = {0x01, 0x04, 0x06, 0x0b, 0x0c, 0x0e};
    for (unsigned i = 0; i < sizeof(types); i++) {
        memset(s, 0, sizeof(s)); set_sig(s);
        set_entry(s, 0, types[i], 2048, 100);
        CHECK(mbr_find_fat_partition(s, DISK, &start, &count) == 1, "accepts a known FAT type");
    }

    if (tests_failed == 0) {
        printf("test_mbr: %d/%d checks passed\n", tests_run, tests_run);
        return 0;
    }
    printf("test_mbr: %d/%d checks FAILED\n", tests_failed, tests_run);
    return 1;
}
