/*
 * kernel/fs/fat.h — v0.5 G-D FAT16 read-only filesystem.
 *
 * Split, like every driver in this project, into pure host-tested logic and
 * QEMU-proven mechanism:
 *   - This header holds the HARDWARE-INDEPENDENT logic: BPB parsing + layout
 *     derivation, the official Microsoft FAT-type determination, cluster->LBA
 *     math, 16-bit FAT-chain following, and 8.3 directory-entry accessors. All
 *     of it is `static inline`, reads fields byte-by-byte (endian-correct, no
 *     packed-struct aliasing), and is exercised in tests/kernel/test_fat.c
 *     against a REAL FAT16 image authored by mtools' mformat/mcopy — a genuine,
 *     independently-produced filesystem, not a self-encoded fixture (rule 3).
 *   - fat.c holds the mechanism: it pulls sectors through the block layer
 *     (kernel/fs/block.h) and drives these parsers over the real bytes. Proven
 *     only in QEMU (fat_selftest + tests/integration/fat_read_test.py).
 *
 * Scope (rule 5): FAT16. FAT12 and FAT32 are DETECTED (the real cluster-count
 * algorithm) but REJECTED at mount with a clear reason — see ADR-0015 for why
 * FAT16 is the chosen variant. Long file names (LFN) are skipped; only short 8.3
 * names are read/written. G-D added reading; G-E (ADR-0016) adds CREATING a file
 * in the root directory: allocate a cluster chain, write the data, keep all FAT
 * copies in sync, and add the directory entry. Overwrite/append/delete and
 * subdirectories remain later work.
 */
#ifndef BUDDY_FS_FAT_H
#define BUDDY_FS_FAT_H

#include <stdint.h>

/* ---- little-endian field readers (a FAT volume is always little-endian) ---- */
static inline uint16_t fat_rd16(const uint8_t *p, uint32_t off)
{
    return (uint16_t)((uint16_t)p[off] | ((uint16_t)p[off + 1] << 8));
}
static inline uint32_t fat_rd32(const uint8_t *p, uint32_t off)
{
    return (uint32_t)p[off]            | ((uint32_t)p[off + 1] << 8) |
           ((uint32_t)p[off + 2] << 16) | ((uint32_t)p[off + 3] << 24);
}

/* ---- little-endian field writers (G-E) — symmetric to the readers above.
 * Individual byte stores only, never a bulk copy, so nothing here can be lowered
 * to a memset/memcpy the freestanding kernel does not link (nm-clean). ---- */
static inline void fat_wr16(uint8_t *p, uint32_t off, uint16_t v)
{
    p[off]     = (uint8_t)(v & 0xFFu);
    p[off + 1] = (uint8_t)((v >> 8) & 0xFFu);
}
static inline void fat_wr32(uint8_t *p, uint32_t off, uint32_t v)
{
    p[off]     = (uint8_t)(v & 0xFFu);
    p[off + 1] = (uint8_t)((v >> 8) & 0xFFu);
    p[off + 2] = (uint8_t)((v >> 16) & 0xFFu);
    p[off + 3] = (uint8_t)((v >> 24) & 0xFFu);
}

/* ---- FAT type, per the cluster-count thresholds in the MS FAT spec ---- */
enum fat_type { FAT_TYPE_FAT12 = 12, FAT_TYPE_FAT16 = 16, FAT_TYPE_FAT32 = 32 };

/* ---- directory-entry attribute bits + sentinels ---- */
#define FAT_ATTR_READ_ONLY 0x01u
#define FAT_ATTR_HIDDEN    0x02u
#define FAT_ATTR_SYSTEM    0x04u
#define FAT_ATTR_VOLUME_ID 0x08u
#define FAT_ATTR_DIRECTORY 0x10u
#define FAT_ATTR_ARCHIVE   0x20u
#define FAT_ATTR_LFN       0x0Fu  /* RO|HID|SYS|VOL: a long-file-name fragment */

#define FAT_DIRENT_SIZE      32u
#define FAT_DIRENT_FREE      0xE5u /* this slot is deleted/free               */
#define FAT_DIRENT_END       0x00u /* this and all following slots are free   */
#define FAT_DIRENT_KANJI_E5  0x05u /* name[0]==0x05 means a real leading 0xE5 */

/* FAT16 end-of-chain marker: any value >= 0xFFF8 terminates a cluster chain;
 * 0xFFF7 marks a bad cluster. Cluster numbers 0 and 1 are reserved. */
#define FAT16_EOC_MIN 0xFFF8u
#define FAT16_BAD     0xFFF7u
/* Canonical value the WRITER stores to terminate a chain (G-E). Any value
 * >= FAT16_EOC_MIN is a valid EOC; 0xFFFF is what mtools/DOS conventionally
 * write, so our on-disk chains look exactly like theirs to the cross-check. */
#define FAT16_EOC_WRITE 0xFFFFu
/* Value of a FREE FAT entry. */
#define FAT16_FREE 0x0000u

/* Parsed boot-sector (BPB) fields + derived on-disk layout. All sector counts
 * are absolute LBAs from the start of the volume (which is LBA 0 of the block
 * device here — no partition table; mformat writes a bare, unpartitioned FS). */
struct fat_bpb_info {
    uint16_t bytes_per_sector;
    uint8_t  sectors_per_cluster;
    uint16_t reserved_sectors;
    uint8_t  num_fats;
    uint16_t root_entry_count;
    uint32_t total_sectors;
    uint32_t fat_size_sectors;    /* sectors per FAT */
    /* derived */
    uint32_t fat_start_lba;       /* first FAT                                */
    uint32_t root_dir_start_lba;  /* fixed-size root directory region (FAT12/16)*/
    uint32_t root_dir_sectors;    /* sectors the root directory occupies      */
    uint32_t data_start_lba;      /* first sector of cluster 2                */
    uint32_t count_of_clusters;   /* data clusters (determines the FAT type)  */
    enum fat_type type;
};

/*
 * Parse a 512-byte boot sector into `out`, deriving the full layout and the FAT
 * type via the official algorithm (MS FAT spec: CountofClusters < 4085 => FAT12,
 * < 65525 => FAT16, else FAT32). Returns 0 on success; negative on a malformed
 * BPB. This does NOT reject by type — the caller (fat_mount) decides which types
 * it supports. Validations here are the structural invariants every FAT volume
 * must satisfy for the layout math to be meaningful.
 *
 * Return codes: 0 ok; -1 bad boot signature; -2 bytes_per_sector != 512;
 * -3 sectors_per_cluster not a power of two in [1,128]; -4 num_fats == 0;
 * -5 fat_size == 0; -6 total_sectors == 0; -7 layout overflows total_sectors.
 */
static inline int fat_parse_bpb(const uint8_t *sector0, struct fat_bpb_info *out)
{
    if (fat_rd16(sector0, 510) != 0xAA55u) {
        return -1;  /* missing 0x55 0xAA boot signature */
    }

    out->bytes_per_sector    = fat_rd16(sector0, 11);
    out->sectors_per_cluster = sector0[13];
    out->reserved_sectors    = fat_rd16(sector0, 14);
    out->num_fats            = sector0[16];
    out->root_entry_count    = fat_rd16(sector0, 17);
    uint16_t total16         = fat_rd16(sector0, 19);
    out->fat_size_sectors    = fat_rd16(sector0, 22);
    uint32_t total32         = fat_rd32(sector0, 32);
    out->total_sectors       = (total16 != 0) ? (uint32_t)total16 : total32;

    if (out->bytes_per_sector != 512u) {
        return -2;  /* this kernel's block layer is 512-byte-sector only */
    }
    uint8_t spc = out->sectors_per_cluster;
    if (spc == 0 || (spc & (spc - 1)) != 0 || spc > 128) {
        return -3;  /* must be a power of two, 1..128 */
    }
    if (out->num_fats == 0) {
        return -4;
    }
    if (out->fat_size_sectors == 0) {
        return -5;  /* FAT32 (FATSz16==0) is out of scope; treat as malformed here */
    }
    if (out->total_sectors == 0) {
        return -6;
    }

    /* Derived layout (MS FAT spec formulas). */
    out->root_dir_sectors =
        ((uint32_t)out->root_entry_count * FAT_DIRENT_SIZE +
         (out->bytes_per_sector - 1)) / out->bytes_per_sector;
    out->fat_start_lba      = out->reserved_sectors;
    out->root_dir_start_lba =
        out->reserved_sectors + (uint32_t)out->num_fats * out->fat_size_sectors;
    out->data_start_lba = out->root_dir_start_lba + out->root_dir_sectors;

    if (out->data_start_lba >= out->total_sectors) {
        return -7;  /* reserved + FATs + root dir already exceed the volume */
    }

    uint32_t data_sectors = out->total_sectors - out->data_start_lba;
    out->count_of_clusters = data_sectors / out->sectors_per_cluster;

    if (out->count_of_clusters < 4085u) {
        out->type = FAT_TYPE_FAT12;
    } else if (out->count_of_clusters < 65525u) {
        out->type = FAT_TYPE_FAT16;
    } else {
        out->type = FAT_TYPE_FAT32;
    }
    return 0;
}

/* First LBA of a data cluster (cluster numbering starts at 2). Caller must pass
 * a cluster >= 2; the result is undefined for the reserved clusters 0/1. */
static inline uint32_t fat_cluster_to_lba(const struct fat_bpb_info *b, uint32_t cluster)
{
    return b->data_start_lba + (cluster - 2u) * b->sectors_per_cluster;
}

/* Is `cluster` a valid, in-range data cluster (2 .. count_of_clusters+1)? */
static inline int fat_cluster_in_range(const struct fat_bpb_info *b, uint32_t cluster)
{
    return cluster >= 2u && cluster < (b->count_of_clusters + 2u);
}

/* True if a FAT16 entry value ends the chain (>= 0xFFF8). */
static inline int fat16_is_eoc(uint16_t entry) { return entry >= FAT16_EOC_MIN; }
/* True if a FAT16 entry marks a bad cluster (0xFFF7). */
static inline int fat16_is_bad(uint16_t entry) { return entry == FAT16_BAD; }

/*
 * The FAT16 entry for `cluster` lives at byte offset cluster*2 within the FAT.
 * Because entries are 2 bytes and the sector size (512) is even, an entry never
 * straddles a sector boundary — so the mechanism can read the single FAT sector
 * containing it. These two helpers split that: which FAT sector, and the entry
 * value within that already-loaded sector.
 */
static inline uint32_t fat16_entry_sector(const struct fat_bpb_info *b, uint32_t cluster)
{
    return b->fat_start_lba + (cluster * 2u) / b->bytes_per_sector;
}
static inline uint16_t fat16_entry_in_sector(const struct fat_bpb_info *b,
                                             const uint8_t *fat_sector, uint32_t cluster)
{
    return fat_rd16(fat_sector, (cluster * 2u) % b->bytes_per_sector);
}

/* ---- write-side counterparts (G-E) ----
 * A FAT volume keeps num_fats identical copies of the FAT. When the writer
 * changes an entry it must update EVERY copy or a checker (chkdsk / mtools)
 * would see them diverge. fat16_entry_sector_in_copy gives the LBA of the
 * sector holding `cluster`'s entry within FAT copy `copy` (copy 0 is the same
 * sector fat16_entry_sector returns). fat16_put_entry_in_sector stores the
 * 16-bit entry into an already-loaded FAT sector (endian-correct, no bulk
 * copy) — the read-modify-write of the surrounding entries is the caller's. */
static inline uint32_t fat16_entry_sector_in_copy(const struct fat_bpb_info *b,
                                                  uint8_t copy, uint32_t cluster)
{
    return b->fat_start_lba + (uint32_t)copy * b->fat_size_sectors
           + (cluster * 2u) / b->bytes_per_sector;
}
static inline void fat16_put_entry_in_sector(const struct fat_bpb_info *b,
                                             uint8_t *fat_sector, uint32_t cluster,
                                             uint16_t value)
{
    fat_wr16(fat_sector, (cluster * 2u) % b->bytes_per_sector, value);
}

/* ---- directory-entry (32-byte) accessors ---- */
static inline uint8_t  fat_dirent_attr(const uint8_t *e)      { return e[11]; }
static inline uint16_t fat_dirent_first_cluster(const uint8_t *e)
{
    /* FstClusHI (offset 20) is always 0 on FAT12/16; combine for generality. */
    return (uint16_t)(fat_rd16(e, 26) | (uint16_t)(fat_rd16(e, 20)));
}
static inline uint32_t fat_dirent_file_size(const uint8_t *e) { return fat_rd32(e, 28); }

/* Is this directory slot a real, readable 8.3 file entry? (Not free/deleted,
 * not the end marker, not an LFN fragment, not the volume label.) */
static inline int fat_dirent_is_regular_file(const uint8_t *e)
{
    if (e[0] == FAT_DIRENT_END || e[0] == FAT_DIRENT_FREE) {
        return 0;
    }
    uint8_t attr = fat_dirent_attr(e);
    if ((attr & FAT_ATTR_LFN) == FAT_ATTR_LFN) {
        return 0;  /* long-file-name fragment */
    }
    if (attr & (FAT_ATTR_VOLUME_ID | FAT_ATTR_DIRECTORY)) {
        return 0;  /* volume label or subdirectory (root-only reader) */
    }
    return 1;
}

/*
 * Format the raw 11-byte 8.3 name field into a human-readable "NAME.EXT" (max
 * 12 chars + NUL). Trailing spaces in each part are trimmed; the dot is omitted
 * when there is no extension. A leading 0x05 is restored to 0xE5 (KANJI rule).
 * `out` must have room for 13 bytes.
 */
static inline void fat_dirent_format_name(const uint8_t *e, char *out13)
{
    int o = 0;
    for (int i = 0; i < 8; i++) {
        uint8_t c = e[i];
        if (i == 0 && c == FAT_DIRENT_KANJI_E5) {
            c = 0xE5u;
        }
        if (c == ' ') {
            break;  /* trailing spaces in the base name -> stop */
        }
        out13[o++] = (char)c;
    }
    /* extension */
    int ext_start = o;
    (void)ext_start;
    char ext[3];
    int extlen = 0;
    for (int i = 8; i < 11; i++) {
        if (e[i] == ' ') {
            continue;  /* spaces are padding; a real space is not valid in 8.3 */
        }
        ext[extlen++] = (char)e[i];
    }
    if (extlen > 0) {
        out13[o++] = '.';
        for (int i = 0; i < extlen; i++) {
            out13[o++] = ext[i];
        }
    }
    out13[o] = '\0';
}

/*
 * Pack a query name like "HELLO.TXT" (or "HELLO", or "hello.txt") into the raw
 * 11-byte space-padded, UPPER-CASE 8.3 field for a byte-exact comparison against
 * a directory entry's first 11 bytes. Returns 0 on success, -1 if the name does
 * not fit 8.3 (base > 8 or ext > 3 chars). Lower-case ASCII is upper-cased; this
 * is the canonical short-name matcher (no LFN).
 */
static inline int fat_pack_83(const char *name, uint8_t out11[11])
{
    for (int i = 0; i < 11; i++) {
        out11[i] = ' ';
    }
    int i = 0;
    /* base name (up to 8) */
    int b = 0;
    while (name[i] && name[i] != '.') {
        if (b >= 8) {
            return -1;
        }
        char c = name[i];
        if (c >= 'a' && c <= 'z') {
            c = (char)(c - 'a' + 'A');
        }
        out11[b++] = (uint8_t)c;
        i++;
    }
    if (name[i] == '.') {
        i++;  /* skip the dot */
        int x = 0;
        while (name[i]) {
            if (x >= 3) {
                return -1;
            }
            char c = name[i];
            if (c >= 'a' && c <= 'z') {
                c = (char)(c - 'a' + 'A');
            }
            out11[8 + x] = (uint8_t)c;
            x++;
            i++;
        }
    }
    return 0;
}

/* Does directory entry `e` match the packed 11-byte 8.3 name `packed`? */
static inline int fat_dirent_name_eq(const uint8_t *e, const uint8_t packed[11])
{
    for (int i = 0; i < 11; i++) {
        if (e[i] != packed[i]) {
            return 0;
        }
    }
    return 1;
}

/* ---- write-side directory-entry helpers (G-E) ----
 * A fixed, valid timestamp stamped onto created entries. FAT packs the date as
 * ((year-1980) << 9) | (month << 5) | day and the time as
 * (hour << 11) | (min << 5) | (sec/2). 0x5C21 == 2026-01-01, time 0 == 00:00:00.
 * A real, in-range date keeps pedantic checkers (and `mdir`) happy; the kernel
 * has no wall clock in the masked boot window, so a constant is the honest
 * choice (marked as such — this is not a real modification time). */
#define FAT_FIXED_DATE 0x5C21u
#define FAT_FIXED_TIME 0x0000u

/* Is this 32-byte directory slot free to receive a new entry? 0x00 = never-used
 * (and end-of-directory), 0xE5 = deleted. Both may be overwritten. */
static inline int fat_dirent_is_free_slot(const uint8_t *e)
{
    return e[0] == FAT_DIRENT_END || e[0] == FAT_DIRENT_FREE;
}

/*
 * Fill bytes 11..31 of a 32-byte directory entry `e` (attributes, the fixed
 * timestamps, the first-cluster fields, and the size). The 11-byte 8.3 name
 * (bytes 0..10) is written separately by the caller (in the kernel, through the
 * volatile fat_copy so -O2 cannot synthesize a memcpy). Together those two steps
 * initialise all 32 bytes — no memset is needed. FstClusHI (offset 20) is always
 * 0 on FAT16. Every store here is a single byte or an fat_wr16/fat_wr32, so this
 * is nm-clean and host-testable by round-tripping through the read accessors.
 */
static inline void fat_dirent_set_fields(uint8_t *e, uint8_t attr,
                                         uint16_t first_cluster, uint32_t size)
{
    e[11] = attr;                       /* attributes                        */
    e[12] = 0;                          /* NTRes                             */
    e[13] = 0;                          /* CrtTimeTenth                      */
    fat_wr16(e, 14, FAT_FIXED_TIME);    /* CrtTime                           */
    fat_wr16(e, 16, FAT_FIXED_DATE);    /* CrtDate                           */
    fat_wr16(e, 18, FAT_FIXED_DATE);    /* LstAccDate                        */
    fat_wr16(e, 20, 0);                 /* FstClusHI (0 on FAT12/16)         */
    fat_wr16(e, 22, FAT_FIXED_TIME);    /* WrtTime                           */
    fat_wr16(e, 24, FAT_FIXED_DATE);    /* WrtDate                           */
    fat_wr16(e, 26, first_cluster);     /* FstClusLO                         */
    fat_wr32(e, 28, size);              /* FileSize                          */
}

/* ======================================================================== *
 *  Mechanism API — implemented in fat.c, proven only in QEMU.
 *
 *  These pull sectors through the block layer (kernel/fs/block.h) and drive
 *  the pure parsers above over the real on-disk bytes. Declared here but never
 *  called by the host test (tests/kernel/test_fat.c), exactly as ata.h declares
 *  ata_identify/ata_read_sectors without the host test linking ata.c — so there
 *  is nothing to stub and the pure/mechanism split stays honest (rule 3).
 * ======================================================================== */
struct block_device;   /* forward declaration; fat.c includes block.h */

struct fat_fs {
    struct block_device *bd;
    struct fat_bpb_info  bpb;
};

/* Mount the FAT16 filesystem on block device `bd`: read sector 0, parse the BPB,
 * and require FAT16. Returns 0 on success; -1 if the boot-sector read failed; a
 * negative fat_parse_bpb() code on a malformed BPB; -20 if the volume is a valid
 * but unsupported FAT type (FAT12/FAT32 — see ADR-0015). */
int fat_mount(struct fat_fs *fs, struct block_device *bd);

/* Read the whole file named `name83` ("HELLO.TXT", case-insensitive) into `buf`
 * (capacity `cap` bytes), following its FAT16 cluster chain. On success returns
 * 0 and sets *out_size to the byte count copied. Errors: -1 not found; -2 buffer
 * too small; -3 out-of-range/cyclic cluster chain; -4 a block read failed. */
int fat_read_file(struct fat_fs *fs, const char *name83, void *buf,
                  uint32_t cap, uint32_t *out_size);

/* Stat a regular file: look up `name83` in the root directory and report its
 * size and first cluster without reading any data. On success returns 0 and sets
 * *out_size (bytes) and, if non-NULL, *out_first_cluster. Errors: -1 not found /
 * name not 8.3; -4 a block read failed. (Added for the G-E VFS: cheap metadata
 * lookup so vfs_open can size a read handle without pulling the file in.) */
int fat_stat(struct fat_fs *fs, const char *name83, uint32_t *out_size,
             uint32_t *out_first_cluster);

/* Ranged (streaming) read: copy up to `cap` bytes of `name83` starting at byte
 * offset `file_off`, following the cluster chain from the start and skipping to
 * the landing cluster/sector. On success returns 0 and sets *out_read to the
 * bytes actually copied — which is min(cap, size - file_off), or 0 when file_off
 * is at/after EOF (a valid, non-error short read). Errors: -1 not found / name
 * not 8.3; -3 out-of-range/cyclic chain or a chain that ends before `file_off`
 * (corrupt); -4 a block read failed. This is the primitive the VFS read cursor
 * advances over; it re-walks the chain each call (O(file_off/clustersize)), which
 * is fine for the small files the minimal VFS serves — a seek cache is later
 * work. fat_read_file (the G-D whole-file reader) is deliberately left untouched. */
int fat_read_file_at(struct fat_fs *fs, const char *name83, uint32_t file_off,
                     void *buf, uint32_t cap, uint32_t *out_read);

/* Enumerate regular files in the root directory, invoking `cb(ctx, name, size)`
 * for each. Returns the count visited, or -1 on a block read error. */
int fat_list_root(struct fat_fs *fs,
                  void (*cb)(void *ctx, const char *name, uint32_t size),
                  void *ctx);

/* Does a regular file named `name83` exist in the root directory? Returns 1 if
 * present, 0 if absent, -4 on a block read error. (A thin, side-effect-free peek
 * used to detect the SCRATCH.TAG write-authorization marker.) */
int fat_file_exists(struct fat_fs *fs, const char *name83);

/* Largest file the G-E writer will create, in clusters. Bounds the on-stack/
 * static cluster list and keeps the writer lightweight (rule 5); a create beyond
 * this returns -33. At the usual 1-sector clusters that is 64 KiB, ample for the
 * multi-cluster write proof. Larger/growable files are later work. */
#define FAT_MAX_FILE_CLUSTERS 128u

/*
 * Create a NEW regular file `name83` in the root directory with `size` bytes from
 * `data`, following the safe commit order: write the data clusters, then link all
 * FAT copies, then write the directory entry last (the entry is the commit point,
 * so an interruption leaves at worst an unreferenced cluster chain, never a
 * dangling directory entry). The file must not already exist. Returns 0 on
 * success; -1 name not 8.3; -4 a block read/write failed; -30 not enough free
 * clusters; -31 a file of that name already exists; -32 the root directory is
 * full; -33 the file needs more than FAT_MAX_FILE_CLUSTERS clusters.
 *
 * G-E scope: create-only (no overwrite/append), root directory only. Not
 * re-entrant (shares fat.c's static sector buffers); the boot self-test is the
 * only caller and runs single-threaded in the masked window.
 */
int fat_create_file(struct fat_fs *fs, const char *name83,
                    const void *data, uint32_t size);

#endif /* BUDDY_FS_FAT_H */
