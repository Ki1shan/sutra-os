/*
 * kernel/fs/mbr.h — classic MBR partition-table probe (pure, host-tested).
 *
 * The combined bootable release disk is MBR-partitioned: LBA0 is a real MBR (the
 * Limine BIOS boot code + a 4-entry partition table), and the FAT16 the kernel
 * mounts lives INSIDE partition 1, not at LBA0. Limine's `bios-install` requires
 * an MBR device, so it would clobber a BPB placed at LBA0; keeping the FAT in a
 * partition lets the bootloader own sector 0 and the filesystem own the partition.
 *
 * This header is the ONLY partition-awareness in the kernel: given sector 0, it
 * finds a FAT-typed primary partition and returns its start/size. All arithmetic
 * is pure (no I/O), so it is host-tested in tests/kernel/test_mbr.c; the caller
 * (kernel_main storage self-test) offsets the block device by the returned start
 * and mounts FAT exactly as it does for an unpartitioned superfloppy (rule 6).
 *
 * Bare superfloppy disks (all existing fixtures) carry a FAT BPB at LBA0, not an
 * MBR, so the caller tries fat_parse_bpb(LBA0) FIRST and only consults this probe
 * when that fails — existing disks never take the partition path (zero regression).
 */
#ifndef BUDDY_FS_MBR_H
#define BUDDY_FS_MBR_H

#include <stdint.h>

/* Partition types that carry a FAT filesystem we can mount (FAT12/16/16B/LBA). */
static inline int mbr_is_fat_type(uint8_t t)
{
    return t == 0x01 || t == 0x04 || t == 0x06 ||
           t == 0x0b || t == 0x0c || t == 0x0e;
}

static inline uint32_t mbr_rd32(const uint8_t *p, int off)
{
    return (uint32_t)p[off]        | ((uint32_t)p[off + 1] << 8) |
          ((uint32_t)p[off + 2] << 16) | ((uint32_t)p[off + 3] << 24);
}

/*
 * Scan sector 0 for the first FAT-typed primary partition whose extent lies
 * wholly within a `total_sectors`-sector disk. Returns 1 and fills *start_out /
 * *count_out (in sectors) on success, else 0. Requires the 0x55AA boot signature
 * and a non-zero, in-range start+count (a start of 0 would alias the MBR itself).
 */
static inline int mbr_find_fat_partition(const uint8_t *sector0,
                                         uint32_t total_sectors,
                                         uint32_t *start_out,
                                         uint32_t *count_out)
{
    if (sector0[510] != 0x55 || sector0[511] != 0xAA) {
        return 0;   /* no MBR/boot signature — not a partitioned disk */
    }
    for (int i = 0; i < 4; i++) {
        const uint8_t *e = sector0 + 446 + i * 16;
        if (!mbr_is_fat_type(e[4])) {
            continue;
        }
        uint32_t start = mbr_rd32(e, 8);
        uint32_t count = mbr_rd32(e, 12);
        if (start == 0 || count == 0) {
            continue;                       /* empty or MBR-aliasing entry */
        }
        if (start >= total_sectors ||
            (uint64_t)start + count > (uint64_t)total_sectors) {
            continue;                       /* extent runs off the disk */
        }
        if (start_out) *start_out = start;
        if (count_out) *count_out = count;
        return 1;
    }
    return 0;
}

#endif /* BUDDY_FS_MBR_H */
