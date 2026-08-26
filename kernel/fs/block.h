/*
 * kernel/fs/block.h — v0.5 G-D thin block-device interface.
 *
 * The single seam between a storage driver (today: the G-C ATA PIO driver) and a
 * filesystem (today: the G-D FAT16 reader). A block device is "something you can
 * read/write fixed-size sectors from/to, addressed by LBA" — nothing more (rule
 * 5, lightweight). FAT talks ONLY to this interface, never to ata.c directly, so
 * a second block backend (a ramdisk, a second disk, a future DMA/AHCI driver)
 * can be dropped in under the same filesystem without touching FAT (rule 6).
 *
 * The dispatch + range-validation logic here is pure (no hardware, no I/O): it is
 * host-tested in tests/kernel/test_block.c against a RAM-backed mock device. The
 * privileged transfer lives in the concrete driver behind ->read/->write and is
 * proven only in QEMU. Range checks are BELT-AND-SUSPENDERS over the ATA driver's
 * own ata_lba28_valid(): the block layer rejects out-of-range requests before the
 * driver is ever called, so a filesystem bug that computes a wild LBA is caught
 * at the seam rather than issued to hardware.
 */
#ifndef BUDDY_FS_BLOCK_H
#define BUDDY_FS_BLOCK_H

#include <stdint.h>

struct block_device {
    /* Transfer `count` sectors starting at `lba`. Return 0 on success, -1 on
     * error. The block layer guarantees, before calling, that the request is in
     * range and count > 0, so implementations need not re-check the range. */
    int (*read)(struct block_device *dev, uint32_t lba, uint32_t count, void *buf);
    int (*write)(struct block_device *dev, uint32_t lba, uint32_t count, const void *buf);
    uint32_t    sector_size;    /* bytes per sector (512 for ATA)          */
    uint32_t    total_sectors;  /* addressable sector count                */
    const char *name;           /* for diagnostics, e.g. "ata0"            */
    void       *drvdata;        /* driver-private (unused by the seam)     */
};

/* Is [lba, lba+count) a valid, non-empty range wholly within the device? */
static inline int block_range_valid(const struct block_device *dev,
                                    uint32_t lba, uint32_t count)
{
    if (!dev || count == 0) {
        return 0;
    }
    if (lba >= dev->total_sectors) {
        return 0;
    }
    if ((uint64_t)lba + (uint64_t)count > (uint64_t)dev->total_sectors) {
        return 0;  /* transfer would run off the end of the device */
    }
    return 1;
}

/* Read `count` sectors at `lba` into `buf`. Returns 0 on success, -1 if the
 * request is out of range, the device is malformed, or the driver reports an
 * error. Validates BEFORE dispatching so a bad LBA never reaches hardware. */
static inline int block_read(struct block_device *dev, uint32_t lba,
                             uint32_t count, void *buf)
{
    if (!block_range_valid(dev, lba, count) || !dev->read) {
        return -1;
    }
    return dev->read(dev, lba, count, buf);
}

/* Write `count` sectors at `lba` from `buf`. Same contract as block_read().
 * (No filesystem writes through this until G-E; the seam is symmetric now so
 * G-E's FAT-write path needs no interface change — rule 6.) */
static inline int block_write(struct block_device *dev, uint32_t lba,
                              uint32_t count, const void *buf)
{
    if (!block_range_valid(dev, lba, count) || !dev->write) {
        return -1;
    }
    return dev->write(dev, lba, count, buf);
}

#endif /* BUDDY_FS_BLOCK_H */
