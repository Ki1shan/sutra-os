/*
 * kernel/drivers/ata.c
 *
 * See ata.h and ADR-0014. The privileged half of the ATA PIO block driver: real
 * programmed I/O against the primary IDE channel (ports 0x1F0-0x1F7 + the control
 * register at 0x3F6), fully polled. This is fixed, well-documented PC hardware
 * (same confidence class as pic.c's 8259 sequence and rtc.c's CMOS access), not
 * a moving spec.
 *
 * All hardware-independent logic (IDENTIFY parsing, LBA/request validation, the
 * drive/head byte) is host-tested inline in ata.h; this file is only the port
 * mechanism, proven in QEMU by ata_selftest(). No dynamic allocation, no
 * interrupts — every wait is a bounded spin so an absent/wedged drive returns an
 * error rather than hanging boot (the same discipline as rtc.c's read guard).
 */

#include "ata.h"
#include "../arch/x86_64/cpu/io.h"
#include "../fs/block.h"
#include <stdint.h>

/* Primary IDE channel — command block at 0x1F0, control block at 0x3F6. */
#define ATA_IO_BASE       0x1F0
#define ATA_REG_DATA      (ATA_IO_BASE + 0) /* 16-bit PIO data port            */
#define ATA_REG_ERROR     (ATA_IO_BASE + 1) /* read: error register            */
#define ATA_REG_SECCOUNT  (ATA_IO_BASE + 2)
#define ATA_REG_LBA_LO    (ATA_IO_BASE + 3)
#define ATA_REG_LBA_MID   (ATA_IO_BASE + 4)
#define ATA_REG_LBA_HI    (ATA_IO_BASE + 5)
#define ATA_REG_DRIVEHEAD (ATA_IO_BASE + 6)
#define ATA_REG_STATUS    (ATA_IO_BASE + 7) /* read: status                    */
#define ATA_REG_COMMAND   (ATA_IO_BASE + 7) /* write: command                  */
#define ATA_REG_ALTSTATUS 0x3F6             /* read: alt status (no side effect)*/

/* Status register bits. */
#define ATA_SR_BSY  0x80 /* busy                                    */
#define ATA_SR_DRDY 0x40 /* device ready                            */
#define ATA_SR_DF   0x20 /* device fault                            */
#define ATA_SR_DRQ  0x08 /* data request ready                      */
#define ATA_SR_ERR  0x01 /* error (details in the error register)   */

/* Commands. */
#define ATA_CMD_READ_PIO    0x20
#define ATA_CMD_WRITE_PIO   0x30
#define ATA_CMD_CACHE_FLUSH 0xE7
#define ATA_CMD_IDENTIFY    0xEC

#define ATA_SELECT_MASTER   0xA0 /* drive/head value to select master for IDENTIFY */
#define ATA_FLOATING_BUS    0xFF /* status on a channel with no drive attached      */

/* Bounded spin guard, matching rtc.c's RTC_READ_GUARD philosophy: a present drive
 * in QEMU clears BSY almost immediately, so this ceiling is only ever reached by
 * an absent/wedged drive, in which case we return an error instead of hanging. */
#define ATA_POLL_GUARD 1000000

/* Driver-owned record of the identified primary master, so read/write can
 * self-validate (present? within total_sectors?) without the caller re-supplying
 * it. Field-by-field only — never a struct copy (would emit an implicit memcpy). */
static int      g_present;
static uint32_t g_total_sectors;

/*
 * ~400ns settle after a drive-select or command register write before the status
 * register is guaranteed valid. Reading the ALTERNATE status register has no side
 * effects (unlike the primary status read, which clears a pending IRQ) and each
 * read burns one bus cycle; four reads give the required delay. Standard idiom.
 */
static void ata_io_delay(void)
{
    (void)inb(ATA_REG_ALTSTATUS);
    (void)inb(ATA_REG_ALTSTATUS);
    (void)inb(ATA_REG_ALTSTATUS);
    (void)inb(ATA_REG_ALTSTATUS);
}

/* Wait for BSY to clear. Returns 0 when clear, -1 on timeout. */
static int ata_wait_bsy_clear(void)
{
    for (uint32_t i = 0; i < ATA_POLL_GUARD; i++) {
        if (!(inb(ATA_REG_STATUS) & ATA_SR_BSY)) {
            return 0;
        }
    }
    return -1;
}

/*
 * Wait until the drive is ready to transfer a sector: BSY clear and DRQ set.
 * Returns -1 immediately if the drive raises ERR or DF, or on timeout. This is
 * the per-sector handshake for both READ and WRITE PIO.
 */
static int ata_wait_drq(void)
{
    for (uint32_t i = 0; i < ATA_POLL_GUARD; i++) {
        uint8_t s = inb(ATA_REG_STATUS);
        if (s & (ATA_SR_ERR | ATA_SR_DF)) {
            return -1;
        }
        if (!(s & ATA_SR_BSY) && (s & ATA_SR_DRQ)) {
            return 0;
        }
    }
    return -1;
}

int ata_identify(struct ata_device *dev)
{
    dev->present = 0;
    dev->total_sectors = 0;
    dev->model[0] = '\0';
    g_present = 0;
    g_total_sectors = 0;

    /* Select the master; give it the select-settle delay. */
    outb(ATA_REG_DRIVEHEAD, ATA_SELECT_MASTER);
    ata_io_delay();

    /* Floating-bus fast path: with no drive on the channel the data lines float
     * high and status reads 0xFF (a value a present drive never shows). Bail
     * immediately so a diskless boot — every plain `make run`, and every prior
     * QEMU regression that attaches only a CD — does not spin the full guard. */
    if (inb(ATA_REG_STATUS) == ATA_FLOATING_BUS) {
        return -1;
    }

    if (ata_wait_bsy_clear() != 0) {
        return -1;
    }

    /* Zero the addressing registers, then issue IDENTIFY DEVICE. */
    outb(ATA_REG_SECCOUNT, 0);
    outb(ATA_REG_LBA_LO, 0);
    outb(ATA_REG_LBA_MID, 0);
    outb(ATA_REG_LBA_HI, 0);
    outb(ATA_REG_COMMAND, ATA_CMD_IDENTIFY);

    /* status==0 => no device at this position. */
    if (inb(ATA_REG_STATUS) == 0) {
        return -1;
    }

    if (ata_wait_bsy_clear() != 0) {
        return -1;
    }

    /* An ATA disk leaves LBA mid/hi at 0 here; a non-ATA device (ATAPI CD-ROM,
     * SATA) writes its signature into them. Reject non-ATA — this is how the
     * primary master is told apart from, e.g., an attached CD-ROM. */
    if (inb(ATA_REG_LBA_MID) != 0 || inb(ATA_REG_LBA_HI) != 0) {
        return -1;
    }

    if (ata_wait_drq() != 0) {
        return -1;
    }

    /* Read the 256-word IDENTIFY block. inw() is a volatile port read, so this
     * loop is never lowered to an implicit memcpy (nm-clean). */
    uint16_t id[256];
    for (int i = 0; i < 256; i++) {
        id[i] = inw(ATA_REG_DATA);
    }

    ata_identify_model(id, dev->model);
    dev->total_sectors = ata_identify_total_sectors_28(id);
    dev->present = 1;

    g_present = 1;
    g_total_sectors = dev->total_sectors;
    return 0;
}

/* Program the drive/head + LBA + count registers common to READ and WRITE. */
static void ata_setup_transfer(uint32_t lba, uint8_t count)
{
    outb(ATA_REG_DRIVEHEAD, ata_drivehead_lba28(0, lba));
    ata_io_delay();
    outb(ATA_REG_SECCOUNT, count); /* 0 => 256 sectors */
    outb(ATA_REG_LBA_LO,  (uint8_t)(lba));
    outb(ATA_REG_LBA_MID, (uint8_t)(lba >> 8));
    outb(ATA_REG_LBA_HI,  (uint8_t)(lba >> 16));
}

int ata_read_sectors(uint32_t lba, uint8_t count, void *buf)
{
    uint32_t sectors = (count == 0) ? 256u : (uint32_t)count;

    if (!g_present) {
        return -1;
    }
    if (!ata_lba28_valid(lba, sectors, g_total_sectors)) {
        return -1;
    }
    if (ata_wait_bsy_clear() != 0) {
        return -1;
    }

    ata_setup_transfer(lba, count);
    outb(ATA_REG_COMMAND, ATA_CMD_READ_PIO);

    uint16_t *p = (uint16_t *)buf;
    for (uint32_t s = 0; s < sectors; s++) {
        if (ata_wait_drq() != 0) {
            return -1;
        }
        for (int i = 0; i < 256; i++) {
            *p++ = inw(ATA_REG_DATA); /* volatile port read: not a memcpy */
        }
        ata_io_delay(); /* settle before polling status for the next sector */
    }
    return 0;
}

int ata_write_sectors(uint32_t lba, uint8_t count, const void *buf)
{
    uint32_t sectors = (count == 0) ? 256u : (uint32_t)count;

    if (!g_present) {
        return -1;
    }
    if (!ata_lba28_valid(lba, sectors, g_total_sectors)) {
        return -1;
    }
    if (ata_wait_bsy_clear() != 0) {
        return -1;
    }

    ata_setup_transfer(lba, count);
    outb(ATA_REG_COMMAND, ATA_CMD_WRITE_PIO);

    const uint16_t *p = (const uint16_t *)buf;
    for (uint32_t s = 0; s < sectors; s++) {
        if (ata_wait_drq() != 0) {
            return -1;
        }
        for (int i = 0; i < 256; i++) {
            outw(ATA_REG_DATA, *p++); /* volatile port write: not a memcpy */
        }
        ata_io_delay();
    }

    /* Commit: FLUSH CACHE, then wait for it to complete. Without this the write
     * may linger in the drive's cache and a host-side inspection of the backing
     * image (the integration test's independent check) could miss it. */
    outb(ATA_REG_COMMAND, ATA_CMD_CACHE_FLUSH);
    if (ata_wait_bsy_clear() != 0) {
        return -1;
    }
    return 0;
}

/* ======================================================================== *
 *  Block-device adapter (rule 6): the filesystem layer sees only a generic
 *  struct block_device and never calls ata_read_sectors/ata_write_sectors —
 *  nor any 0x1F0-port constant — directly. These thunks translate a 32-bit
 *  LBA range into the driver's 8-bit (<=256) per-request count, so a caller
 *  can read/write an arbitrarily long run in one call. A chunk of exactly 256
 *  is passed as (uint8_t)256 == 0, which the driver already treats as 256.
 * ======================================================================== */
static int ata_bd_read(struct block_device *dev, uint32_t lba, uint32_t count, void *buf)
{
    (void)dev;
    uint8_t *p = (uint8_t *)buf;
    while (count > 0) {
        uint32_t chunk = (count > 256u) ? 256u : count;
        if (ata_read_sectors(lba, (uint8_t)chunk, p) != 0) {
            return -1;
        }
        lba   += chunk;
        p     += chunk * 512u;   /* pointer math, not a copy */
        count -= chunk;
    }
    return 0;
}

static int ata_bd_write(struct block_device *dev, uint32_t lba, uint32_t count, const void *buf)
{
    (void)dev;
    const uint8_t *p = (const uint8_t *)buf;
    while (count > 0) {
        uint32_t chunk = (count > 256u) ? 256u : count;
        if (ata_write_sectors(lba, (uint8_t)chunk, p) != 0) {
            return -1;
        }
        lba   += chunk;
        p     += chunk * 512u;
        count -= chunk;
    }
    return 0;
}

struct block_device *ata_block_device(void)
{
    /* Field-by-field into a static, exactly like g_present above — never a struct
     * initializer copy (which -O2 could lower to a memcpy this kernel won't link). */
    static struct block_device bd;
    if (!g_present) {
        return 0;   /* no disk identified */
    }
    bd.read          = ata_bd_read;
    bd.write         = ata_bd_write;
    bd.sector_size   = 512u;
    bd.total_sectors = g_total_sectors;
    bd.name          = "ata0";
    bd.drvdata       = 0;
    return &bd;
}
