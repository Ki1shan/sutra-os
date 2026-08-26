/*
 * kernel/drivers/ata.h
 *
 * Minimal ATA (IDE) PIO block driver — v0.5 G-C. Primary bus, master drive,
 * 28-bit LBA, fully POLLED (no IRQ14). The rationale for PIO+polled over
 * IRQ-driven / DMA / AHCI is recorded in ADR-0014; the short version is that a
 * development-first OS needs a correct, dependency-free way to get bytes on and
 * off a disk before it needs a fast one, and polled PIO is the smallest such
 * mechanism that this kernel's existing masked-interrupt boot window can prove.
 *
 * Split exactly as everywhere else in this project (cf. rtc.h/rtc.c,
 * keyboard.h/keyboard_decode.c): the hardware-INDEPENDENT logic — IDENTIFY-word
 * parsing, LBA/request validation, the drive/head byte composition — lives
 * inline HERE so tests/kernel/test_ata.c exercises it on the host with no port
 * I/O (rule 3, a real test of real logic). The privileged mechanism — the actual
 * status-register polling and the 16-bit PIO data transfer in ata.c — is proven
 * only in real QEMU by ata_selftest() against a raw disk attached with
 * `-drive if=ide,index=0` (the write-then-read-back gate), never faked here.
 *
 * These parsers operate on the 256-word (512-byte) block the IDENTIFY DEVICE
 * command returns; word offsets are per the ATA/ATAPI-6 spec.
 */

#ifndef BUDDY_ATA_H
#define BUDDY_ATA_H

#include <stdint.h>

/* Result of a successful IDENTIFY on the primary master. */
struct ata_device {
    int      present;        /* 1 if IDENTIFY succeeded and the device is ATA   */
    char     model[41];      /* NUL-terminated, trailing spaces trimmed         */
    uint32_t total_sectors;  /* 28-bit addressable sector count (IDENTIFY 60/61)*/
};

/*
 * IDENTIFY word 60/61 hold the total number of user-addressable sectors as a
 * little-endian dword (word 60 = low half, word 61 = high half). For a 28-bit
 * LBA device this never exceeds 2^28. Pure; host-tested.
 */
static inline uint32_t ata_identify_total_sectors_28(const uint16_t *id)
{
    return (uint32_t)id[60] | ((uint32_t)id[61] << 16);
}

/*
 * IDENTIFY words 27..46 hold the 40-character model string as 20 words, ASCII,
 * byte-SWAPPED within each word (the first character of a pair is the HIGH byte).
 * Extract into a caller buffer of at least 41 bytes, NUL-terminate, and trim
 * trailing spaces (the field is space-padded). Embedded spaces are preserved.
 * Pure; host-tested. The de-interleaving byte-swap is deliberately not a straight
 * dst[i]=src[i] copy, so the compiler cannot lower it to an implicit memcpy
 * (nm-clean discipline — see ADR-0013's memcpy/memset note).
 */
static inline void ata_identify_model(const uint16_t *id, char *out41)
{
    for (int w = 0; w < 20; w++) {
        out41[2 * w]     = (char)(id[27 + w] >> 8);
        out41[2 * w + 1] = (char)(id[27 + w] & 0xFF);
    }
    out41[40] = '\0';
    for (int i = 39; i >= 0; i--) {
        if (out41[i] == ' ') {
            out41[i] = '\0';
        } else {
            break;
        }
    }
}

/*
 * Validate a resolved read/write request against the 28-bit LBA addressing
 * format and, when known, the device size. `count` is the RESOLVED sector count
 * in 1..256 (the driver maps the register's 0==256 convention before calling —
 * so 0 is invalid here, unambiguously). Rejects: a zero or >256 count; an LBA at
 * or beyond the 2^28 address space; a transfer that would run the auto-
 * incrementing LBA past 2^28; and, when `total` is nonzero, a transfer past the
 * end of the device. `total`==0 means "unknown" (validate format only). Pure;
 * host-tested.
 */
static inline int ata_lba28_valid(uint32_t lba, uint32_t count, uint32_t total)
{
    if (count == 0 || count > 256) {
        return 0;
    }
    if (lba >= (1u << 28)) {
        return 0;
    }
    if ((uint64_t)lba + count > (1u << 28)) {
        return 0;
    }
    if (total != 0 && (uint64_t)lba + count > total) {
        return 0;
    }
    return 1;
}

/*
 * Compose the drive/head register byte for 28-bit LBA addressing: bit 6 (0x40)
 * selects LBA mode, bits 7 and 5 (0xA0) are the obsolete-but-required "1"s, bit 4
 * selects master(0)/slave(1), and the low 4 bits carry LBA bits 24..27. Pure;
 * host-tested.
 */
static inline uint8_t ata_drivehead_lba28(int slave, uint32_t lba)
{
    return (uint8_t)(0xE0 | ((slave ? 1 : 0) << 4) | ((lba >> 24) & 0x0F));
}

/*
 * Mechanism (ata.c, QEMU-only — real port I/O). All polled; safe to call with
 * interrupts masked (they are, during the boot self-test window). Every wait is
 * bounded so an absent/wedged drive returns -1 instead of hanging boot.
 */

/* Probe the primary master. Fills *dev (present=0 if none/non-ATA). Returns 0 on
 * a present ATA device, -1 otherwise. Distinguishes a real ATA disk from a
 * floating bus (no drive) and from an ATAPI/SATA device by its signature. */
int ata_identify(struct ata_device *dev);

/* Read/write `count` sectors (count==0 means 256) starting at 28-bit `lba` on the
 * previously-identified primary master. `buf` must hold count*512 bytes. Returns
 * 0 on success, -1 on validation failure, no device, drive error, or timeout.
 * Writes are followed by a FLUSH CACHE so bytes reach the backing store. */
int ata_read_sectors(uint32_t lba, uint8_t count, void *buf);
int ata_write_sectors(uint32_t lba, uint8_t count, const void *buf);

/* Return a struct block_device (kernel/fs/block.h) view of the identified primary
 * master, so the filesystem layer talks to a generic block interface rather than
 * to this driver directly (rule 6). Returns NULL if no disk was found. The pointer
 * is to static storage; ata_identify() must have run first. Its read/write thunks
 * chunk a 32-bit sector count into the driver's 8-bit (<=256) requests. */
struct block_device;   /* forward decl; the adapter is defined in ata.c */
struct block_device *ata_block_device(void);

#endif /* BUDDY_ATA_H */
