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
#include "pci.h"
#include "../mm/pmm.h"
#include <stdint.h>
#include <stddef.h>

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
#define ATA_CMD_READ_DMA    0xC8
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

/* Polled-PIO read of `sectors` (1..256) at `lba` into `buf`. The original read
 * mechanism, unchanged — it is the fallback whenever DMA is not proven, and the
 * reference the DMA self-test compares against. `count8` is the register-form
 * count (0 == 256) matching ata_setup_transfer's convention. */
static int ata_read_sectors_pio(uint32_t lba, uint32_t sectors, uint8_t count8, void *buf)
{
    if (ata_wait_bsy_clear() != 0) {
        return -1;
    }

    ata_setup_transfer(lba, count8);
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

/* Forward decl: the DMA read path (defined below with the bus-master machinery). */
static int      g_dma_ready;
static int      ata_read_sectors_dma(uint32_t lba, uint32_t sectors, void *buf);

int ata_read_sectors(uint32_t lba, uint8_t count, void *buf)
{
    uint32_t sectors = (count == 0) ? 256u : (uint32_t)count;

    if (!g_present) {
        return -1;
    }
    if (!ata_lba28_valid(lba, sectors, g_total_sectors)) {
        return -1;
    }

    /* Fast path: bus-master DMA, but only once ata_dma_init() has PROVEN it on this
     * controller (read-back matched PIO). A DMA error surfaces as -1 rather than
     * silently re-reading via PIO — a working DMA path that suddenly fails is a real
     * fault worth reporting, not something to paper over (the mandate: no swallowed
     * errors). The PIO fallback is chosen once, at init, for the whole session. */
    if (g_dma_ready) {
        return ata_read_sectors_dma(lba, sectors, buf);
    }
    return ata_read_sectors_pio(lba, sectors, count, buf);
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
 *  Bus-master DMA read path (ADR-0014 addendum). Polled PIO transfers every
 *  16-bit word through a port read — one VM exit each under VirtualBox's VT-x,
 *  ~600M per GB, which is why loading the 1.19GB model stalled. Bus-master DMA
 *  hands the controller a physical buffer and lets it move the sectors itself;
 *  the CPU only writes a few registers and polls one status byte per 64KB.
 *
 *  Deliberately minimal (rule 5): READ only (writes stay PIO — small, rare
 *  config commits), primary channel only, ONE 64KB-aligned bounce buffer and a
 *  single-entry PRDT, transfers capped at 64KB so the buffer never straddles a
 *  64KB boundary (the one hard PRDT constraint). x86 DMA is cache-coherent, so
 *  no explicit flush. Completion is POLLED, not IRQ14-driven, so it is safe in
 *  the interrupts-masked boot window and under the IRQ-off g_vfs_lock at runtime.
 *
 *  ponytail: one bounce buffer => one DMA read in flight at a time. The FS lock
 *  above already serialises all block I/O, so that is not an added limit today;
 *  give each channel its own buffer if a second disk/channel ever reads here.
 * ======================================================================== */

/* Primary channel bus-master IDE (BMIDE) register offsets from BAR4's I/O base. */
#define BM_CMD          0x00    /* command:  bit0 start, bit3 direction          */
#define BM_STATUS       0x02    /* status:   bit0 active, bit1 error, bit2 IRQ   */
#define BM_PRDT         0x04    /* dword: physical address of the PRDT           */
#define BM_CMD_START    0x01
#define BM_CMD_READ     0x08    /* direction = device -> memory (a disk read)    */
#define BM_ST_ACTIVE    0x01
#define BM_ST_ERROR     0x02
#define BM_ST_IRQ       0x04

/* Known IDE controllers that expose the PIIX-style BMIDE at BAR4 (QEMU + VBox
 * both default to PIIX3 for an `if=ide` disk; PIIX4 covered for completeness). */
#define IDE_VENDOR_INTEL 0x8086
#define IDE_DEV_PIIX3    0x7010
#define IDE_DEV_PIIX4    0x7111

/* 64KB per DMA op: one PRDT entry, and (with a 64KB-aligned buffer) never crosses
 * a 64KB boundary. 128 sectors * 512 = 65536, which the count field encodes as 0. */
#define ATA_DMA_MAX_SECTORS 128u

static uint16_t g_bmide;         /* BMIDE I/O base (primary channel), 0 if none  */
static uint8_t *g_dma_prdt;      /* HHDM alias of the PRDT (8 bytes used)        */
static uint32_t g_dma_prdt_phys; /* PRDT physical address (< 4GB)                */
static uint8_t *g_dma_buf;       /* HHDM alias of the 64KB-aligned bounce buffer */
static uint32_t g_dma_buf_phys;  /* bounce buffer physical address (64KB-aligned)*/

/* Copy the bounce buffer out to the caller. `len` is always a multiple of 512, so
 * a 64-bit word loop covers it whole when both ends are 8-aligned (the common
 * case: the bounce is page-aligned, FAT's buffers are 8-aligned). Volatile so it
 * is never lowered to a linked memcpy (the nm-clean discipline used throughout). */
static void ata_dma_copy_out(void *dst, const void *src, uint32_t len)
{
    if ((((uintptr_t)dst | (uintptr_t)src) & 7u) == 0u) {
        volatile uint64_t       *d = (volatile uint64_t *)dst;
        const volatile uint64_t *s = (const volatile uint64_t *)src;
        for (uint32_t i = 0; i < len / 8u; i++) {
            d[i] = s[i];
        }
    } else {
        volatile uint8_t       *d = (volatile uint8_t *)dst;
        const volatile uint8_t *s = (const volatile uint8_t *)src;
        for (uint32_t i = 0; i < len; i++) {
            d[i] = s[i];
        }
    }
}

/* One DMA read of `sectors` (1..128) at `lba` into the bounce buffer. Returns 0 on
 * success. Caller guarantees the range and count; g_bmide/g_dma_* are set up. */
static int ata_read_dma_chunk(uint32_t lba, uint32_t sectors)
{
    uint32_t bytes = sectors * 512u;

    /* PRDT[0]: base | (count, 0==64KB) | EOT. Volatile dword writes (nm-clean). */
    volatile uint32_t *prd = (volatile uint32_t *)g_dma_prdt;
    prd[0] = g_dma_buf_phys;
    prd[1] = (bytes & 0xFFFFu) | (1u << 31);

    /* Arm the bus master: stop + direction=read, point it at the PRDT, clear any
     * latched error/IRQ (write-1-to-clear). */
    outb((uint16_t)(g_bmide + BM_CMD), BM_CMD_READ);
    outl((uint16_t)(g_bmide + BM_PRDT), g_dma_prdt_phys);
    outb((uint16_t)(g_bmide + BM_STATUS), BM_ST_ERROR | BM_ST_IRQ);

    /* Issue READ DMA to the drive. sectors<=128 so it fits the 8-bit count as-is. */
    if (ata_wait_bsy_clear() != 0) {
        return -1;
    }
    ata_setup_transfer(lba, (uint8_t)sectors);
    outb(ATA_REG_COMMAND, ATA_CMD_READ_DMA);

    /* Go, then poll the bus-master status until the transfer completes or errors. */
    outb((uint16_t)(g_bmide + BM_CMD), BM_CMD_READ | BM_CMD_START);

    int ok = -1;
    for (uint32_t i = 0; i < ATA_POLL_GUARD; i++) {
        uint8_t st = inb((uint16_t)(g_bmide + BM_STATUS));
        if (st & BM_ST_ERROR) { ok = -1; break; }
        if (st & BM_ST_IRQ)   { ok = 0;  break; }   /* transfer complete */
        if (!(st & BM_ST_ACTIVE)) { ok = 0; break; } /* done, no IRQ latch */
    }

    /* Disarm and acknowledge regardless of outcome. */
    outb((uint16_t)(g_bmide + BM_CMD), BM_CMD_READ);
    outb((uint16_t)(g_bmide + BM_STATUS), BM_ST_ERROR | BM_ST_IRQ);

    if (ok != 0) {
        return -1;
    }
    uint8_t s = inb(ATA_REG_STATUS);
    if (s & (ATA_SR_ERR | ATA_SR_DF)) {
        return -1;
    }
    return 0;
}

/* DMA read of an arbitrary `sectors` run: 64KB per DMA op into the bounce buffer,
 * each chunk copied out to the caller. */
static int ata_read_sectors_dma(uint32_t lba, uint32_t sectors, void *buf)
{
    uint8_t *out = (uint8_t *)buf;
    while (sectors > 0) {
        uint32_t n = (sectors > ATA_DMA_MAX_SECTORS) ? ATA_DMA_MAX_SECTORS : sectors;
        if (ata_read_dma_chunk(lba, n) != 0) {
            return -1;
        }
        ata_dma_copy_out(out, g_dma_buf, n * 512u);
        lba     += n;
        out     += n * 512u;
        sectors -= n;
    }
    return 0;
}

void ata_dma_init(void)
{
    g_dma_ready = 0;
    if (!g_present) {
        return;   /* no disk identified — nothing to accelerate */
    }

    struct pci_device ide;
    if (!pci_find_device(IDE_VENDOR_INTEL, IDE_DEV_PIIX3, &ide) &&
        !pci_find_device(IDE_VENDOR_INTEL, IDE_DEV_PIIX4, &ide)) {
        return;   /* unknown controller — stay on PIO */
    }
    pci_enable_bus_master_io(&ide);

    if (!pci_bar_is_io(ide.bar[4])) {
        return;
    }
    g_bmide = pci_bar_io_base(ide.bar[4]);
    if (g_bmide == 0) {
        return;
    }

    /* PRDT: one page — dword-aligned and, being page-aligned, well within a 64KB
     * boundary. Bounce: 128KB so a 64KB-aligned 64KB window always fits inside. */
    void *prdt_phys = physical_pages_alloc_contiguous(1);
    if (!prdt_phys) {
        return;
    }
    void *raw_phys = physical_pages_alloc_contiguous(32);
    if (!raw_phys) {
        return;
    }
    uint32_t raw     = (uint32_t)(uintptr_t)raw_phys;
    uint32_t aligned = (raw + 0xFFFFu) & ~0xFFFFu;   /* round up to 64KB */

    g_dma_prdt_phys = (uint32_t)(uintptr_t)prdt_phys;
    g_dma_prdt      = (uint8_t *)pmm_phys_to_virt((uint64_t)(uintptr_t)prdt_phys);
    g_dma_buf_phys  = aligned;
    g_dma_buf       = (uint8_t *)pmm_phys_to_virt((uint64_t)aligned);

    /* PROVE it before trusting it: DMA-read LBA 0, PIO-read LBA 0, compare byte
     * for byte. Only an exact match turns DMA on; any disagreement (or a failed
     * transfer) leaves g_dma_ready == 0 and every read stays PIO. */
    g_dma_ready = 1;                       /* tentative, so the chunk helper runs */
    static uint8_t pio_lba0[512];
    if (ata_read_dma_chunk(0, 1) != 0 ||
        ata_read_sectors_pio(0, 1, 1, pio_lba0) != 0) {
        g_dma_ready = 0;
        return;
    }
    for (int i = 0; i < 512; i++) {
        if (((volatile uint8_t *)g_dma_buf)[i] != pio_lba0[i]) {
            g_dma_ready = 0;
            return;
        }
    }
    /* Match — g_dma_ready stays 1. */
}

/* 1 once ata_dma_init() has proven and enabled the DMA read path, else 0 (reads
 * are PIO). Lets the boot self-test report which path is live. */
int ata_dma_active(void)
{
    return g_dma_ready;
}

/* ======================================================================== *
 *  Block-device adapter (rule 6): the filesystem layer sees only a generic
 *  struct block_device and never calls ata_read_sectors/ata_write_sectors —
 *  nor any 0x1F0-port constant — directly. These thunks translate a 32-bit
 *  LBA range into the driver's 8-bit (<=256) per-request count, so a caller
 *  can read/write an arbitrarily long run in one call. A chunk of exactly 256
 *  is passed as (uint8_t)256 == 0, which the driver already treats as 256.
 * ======================================================================== */
/* Sectors added to every block request. 0 = whole disk (superfloppy); a
 * partition start LBA when the mounted FAT lives inside an MBR partition, so
 * partition-relative sector 0 maps to the VBR, not the disk's MBR at LBA0. */
static uint32_t g_part_base;

void ata_set_partition_base(uint32_t base) { g_part_base = base; }

static int ata_bd_read(struct block_device *dev, uint32_t lba, uint32_t count, void *buf)
{
    (void)dev;
    lba += g_part_base;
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
    lba += g_part_base;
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
    /* Range checks are partition-relative when a base is set, so a FS bug can
     * never address past the partition into the MBR/bootloader region. */
    bd.total_sectors = g_total_sectors - g_part_base;
    bd.name          = "ata0";
    bd.drvdata       = 0;
    return &bd;
}
