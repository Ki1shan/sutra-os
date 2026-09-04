/*
 * kernel/fs/fat.c — v0.5 FAT16 mechanism (G-D read, G-E create/write).
 *
 * The block-backed half of the FAT16 driver: it pulls sectors through the block
 * layer (kernel/fs/block.h) and drives the pure parsers/encoders in fat.h over
 * the real on-disk bytes. All hardware-independent logic (BPB parse, cluster/LBA
 * math, FAT-entry read/write encoding, 8.3 name packing, directory-entry field
 * encode/decode) lives in fat.h and is host-tested (tests/kernel/test_fat.c for
 * read, tests/kernel/test_fat_write.c for write) against a real mtools-authored
 * image; this file adds only the I/O plumbing, proven in QEMU by fat_selftest /
 * fat_write_selftest + tests/integration/fat_read_test.py + fat_write_test.py.
 *
 * Memory movement uses fat_copy() — a byte-wise copy through VOLATILE pointers,
 * the same discipline as ipc_copy() (channel.c) and uaccess.c: at -O2 GCC would
 * otherwise lower a variable-length copy loop to a memcpy() call, which this
 * freestanding kernel does not link. `nm` on the built kernel is checked to
 * carry no memcpy/memset reference.
 *
 * Lightweight (rule 5): only ONE sector is ever held at a time per purpose. A
 * FAT16 entry is 2 bytes and the sector size (512) is even, so a cluster's FAT
 * entry never straddles a sector boundary — the next-cluster lookup and the
 * entry write read/modify/write just the single FAT sector containing it, never
 * the whole 65 KiB FAT.
 */

#include "fat.h"
#include "block.h"
#include <stdint.h>

static void fat_copy(void *dst, const void *src, uint32_t len)
{
    volatile uint8_t       *d = (volatile uint8_t *)dst;
    const volatile uint8_t *s = (const volatile uint8_t *)src;
    for (uint32_t i = 0; i < len; i++) {
        d[i] = s[i];
    }
}

/* Distinct single-sector scratch buffers so a FAT lookup never clobbers the
 * directory sector being scanned, nor the data sector being copied out. Kept off
 * the boot stack; only ever filled by block_read (a call — never a lowerable
 * constant fill), so they add no memset either. */
static uint8_t g_dir_sec[512];
static uint8_t g_fat_sec[512];
static uint8_t g_data_sec[512];

int fat_mount(struct fat_fs *fs, struct block_device *bd)
{
    fs->bd = bd;
    if (block_read(bd, 0, 1, g_dir_sec) != 0) {
        return -1;   /* could not read the boot sector */
    }
    int rc = fat_parse_bpb(g_dir_sec, &fs->bpb);
    if (rc != 0) {
        return rc;    /* malformed BPB — propagate the specific parse code */
    }
    if (fs->bpb.type != FAT_TYPE_FAT16) {
        return -20;   /* valid but unsupported FAT type (FAT12/FAT32) */
    }
    return 0;
}

/* Locate a regular-file directory entry by packed 8.3 name in the fixed root
 * directory region; copy its 32 bytes into `out_ent`. Returns 1 if found, 0 if
 * not present, -4 on a block read error. */
static int fat_find_root_entry(struct fat_fs *fs, const uint8_t packed[11],
                               uint8_t out_ent[32])
{
    const struct fat_bpb_info *b = &fs->bpb;
    for (uint32_t s = 0; s < b->root_dir_sectors; s++) {
        if (block_read(fs->bd, b->root_dir_start_lba + s, 1, g_dir_sec) != 0) {
            return -4;
        }
        for (uint32_t o = 0; o < 512u; o += FAT_DIRENT_SIZE) {
            const uint8_t *e = g_dir_sec + o;
            if (e[0] == FAT_DIRENT_END) {
                return 0;   /* no entries past the end marker */
            }
            if (fat_dirent_is_regular_file(e) && fat_dirent_name_eq(e, packed)) {
                fat_copy(out_ent, e, FAT_DIRENT_SIZE);
                return 1;
            }
        }
    }
    return 0;
}

int fat_read_file(struct fat_fs *fs, const char *name83, void *buf,
                  uint32_t cap, uint32_t *out_size)
{
    const struct fat_bpb_info *b = &fs->bpb;

    uint8_t packed[11];
    if (fat_pack_83(name83, packed) != 0) {
        return -1;   /* name is not representable in 8.3 -> cannot exist */
    }

    uint8_t ent[FAT_DIRENT_SIZE];
    int fr = fat_find_root_entry(fs, packed, ent);
    if (fr == -4) {
        return -4;
    }
    if (fr == 0) {
        return -1;   /* not found */
    }

    uint32_t size = fat_dirent_file_size(ent);
    if (size > cap) {
        return -2;   /* caller buffer too small */
    }

    uint8_t  *out     = (uint8_t *)buf;
    uint32_t  cluster = fat_dirent_first_cluster(ent);
    uint32_t  copied  = 0;
    uint32_t  guard   = 0;   /* bound the walk so a cyclic FAT cannot loop forever */

    /* A zero-length file has a valid entry but no allocated cluster: copy nothing. */
    while (copied < size) {
        if (!fat_cluster_in_range(b, cluster)) {
            return -3;   /* chain left the valid data region */
        }
        if (++guard > b->count_of_clusters + 2u) {
            return -3;   /* runaway / cyclic chain */
        }

        uint32_t lba = fat_cluster_to_lba(b, cluster);
        for (uint8_t sc = 0; sc < b->sectors_per_cluster && copied < size; sc++) {
            if (block_read(fs->bd, lba + sc, 1, g_data_sec) != 0) {
                return -4;
            }
            uint32_t n = size - copied;
            if (n > 512u) {
                n = 512u;
            }
            fat_copy(out + copied, g_data_sec, n);
            copied += n;
        }

        /* Follow the chain: read only the single FAT sector holding this entry. */
        if (block_read(fs->bd, fat16_entry_sector(b, cluster), 1, g_fat_sec) != 0) {
            return -4;
        }
        uint16_t next = fat16_entry_in_sector(b, g_fat_sec, cluster);
        if (fat16_is_eoc(next)) {
            break;
        }
        cluster = next;
    }

    *out_size = copied;
    return 0;
}

/*
 * Stat a regular file by name: reuse the same root-directory lookup fat_read_file
 * uses, but stop at the directory entry and report its metadata. No data sectors
 * are touched. Returns 0 (found), -1 (not found / not 8.3), -4 (block error).
 */
int fat_stat(struct fat_fs *fs, const char *name83, uint32_t *out_size,
             uint32_t *out_first_cluster)
{
    uint8_t packed[11];
    if (fat_pack_83(name83, packed) != 0) {
        return -1;
    }
    uint8_t ent[FAT_DIRENT_SIZE];
    int fr = fat_find_root_entry(fs, packed, ent);
    if (fr == -4) {
        return -4;
    }
    if (fr == 0) {
        return -1;   /* not found */
    }
    if (out_size) {
        *out_size = fat_dirent_file_size(ent);
    }
    if (out_first_cluster) {
        *out_first_cluster = fat_dirent_first_cluster(ent);
    }
    return 0;
}

/*
 * Ranged read. Walks the chain from the file's first cluster, skips whole
 * clusters until the one holding byte `file_off`, then copies forward from the
 * in-cluster offset until `cap` bytes are delivered or EOF is reached. The chain
 * walk restarts each call (no per-handle cursor cache) — simple and correct for
 * the small files the minimal VFS serves; a seek cache is later work (rule 5:
 * still only one sector held at a time, via g_fat_sec/g_data_sec). Semantics and
 * error codes are documented in fat.h.
 */
int fat_read_file_at(struct fat_fs *fs, const char *name83, uint32_t file_off,
                     void *buf, uint32_t cap, uint32_t *out_read)
{
    const struct fat_bpb_info *b = &fs->bpb;
    *out_read = 0;

    uint8_t packed[11];
    if (fat_pack_83(name83, packed) != 0) {
        return -1;
    }
    uint8_t ent[FAT_DIRENT_SIZE];
    int fr = fat_find_root_entry(fs, packed, ent);
    if (fr == -4) {
        return -4;
    }
    if (fr == 0) {
        return -1;   /* not found */
    }

    uint32_t size = fat_dirent_file_size(ent);
    if (file_off >= size) {
        return 0;    /* at/after EOF -> 0 bytes, success (not an error) */
    }
    uint32_t want = size - file_off;
    if (want > cap) {
        want = cap;  /* clamp to the caller's buffer */
    }

    uint32_t bpc     = 512u * b->sectors_per_cluster;
    uint32_t cluster = fat_dirent_first_cluster(ent);
    uint32_t skip    = file_off / bpc;   /* whole clusters before the landing one */
    uint32_t guard   = 0;
    uint32_t cached_sec = 0xFFFFFFFFu;

    /* Advance to the cluster containing file_off. The chain must NOT end before
     * we get there: file_off < size, so a short chain here means a corrupt FAT. */
    for (uint32_t i = 0; i < skip; i++) {
        if (!fat_cluster_in_range(b, cluster)) {
            return -3;
        }
        if (++guard > b->count_of_clusters + 2u) {
            return -3;
        }
        uint32_t sec = fat16_entry_sector(b, cluster);
        if (sec != cached_sec) {
            if (block_read(fs->bd, sec, 1, g_fat_sec) != 0) {
                return -4;
            }
            cached_sec = sec;
        }
        uint16_t next = fat16_entry_in_sector(b, g_fat_sec, cluster);
        if (fat16_is_eoc(next)) {
            return -3;   /* chain ended before file_off — inconsistent with size */
        }
        cluster = next;
    }

    uint8_t  *out         = (uint8_t *)buf;
    uint32_t  in_clus_off = file_off % bpc;   /* byte offset within landing cluster */
    uint32_t  got         = 0;

    while (got < want) {
        if (!fat_cluster_in_range(b, cluster)) {
            return -3;
        }
        if (++guard > 2u * (b->count_of_clusters + 2u)) {
            return -3;   /* runaway / cyclic chain */
        }
        uint32_t lba     = fat_cluster_to_lba(b, cluster);
        uint8_t  sc      = (uint8_t)(in_clus_off / 512u);  /* first sector to touch */
        uint32_t sec_off = in_clus_off % 512u;             /* offset within it      */
        for (; sc < b->sectors_per_cluster && got < want; sc++) {
            if (block_read(fs->bd, lba + sc, 1, g_data_sec) != 0) {
                return -4;
            }
            uint32_t avail = 512u - sec_off;
            uint32_t n     = want - got;
            if (n > avail) {
                n = avail;
            }
            fat_copy(out + got, g_data_sec + sec_off, n);
            got     += n;
            sec_off  = 0;   /* only the first sector of the run has a partial start */
        }
        in_clus_off = 0;    /* subsequent clusters start at byte 0 */
        if (got >= want) {
            break;
        }
        uint32_t sec = fat16_entry_sector(b, cluster);
        if (sec != cached_sec) {
            if (block_read(fs->bd, sec, 1, g_fat_sec) != 0) {
                return -4;
            }
            cached_sec = sec;
        }
        uint16_t next = fat16_entry_in_sector(b, g_fat_sec, cluster);
        if (fat16_is_eoc(next)) {
            break;   /* reached EOC exactly at end of data (want honored `size`) */
        }
        cluster = next;
    }

    *out_read = got;
    return 0;
}

int fat_list_root(struct fat_fs *fs,
                  void (*cb)(void *ctx, const char *name, uint32_t size),
                  void *ctx)
{
    const struct fat_bpb_info *b = &fs->bpb;
    int visited = 0;
    for (uint32_t s = 0; s < b->root_dir_sectors; s++) {
        if (block_read(fs->bd, b->root_dir_start_lba + s, 1, g_dir_sec) != 0) {
            return -1;
        }
        for (uint32_t o = 0; o < 512u; o += FAT_DIRENT_SIZE) {
            const uint8_t *e = g_dir_sec + o;
            if (e[0] == FAT_DIRENT_END) {
                return visited;   /* directory ends here */
            }
            if (!fat_dirent_is_regular_file(e)) {
                continue;
            }
            char name[13];
            fat_dirent_format_name(e, name);
            cb(ctx, name, fat_dirent_file_size(e));
            visited++;
        }
    }
    return visited;
}

int fat_file_exists(struct fat_fs *fs, const char *name83)
{
    uint8_t packed[11];
    if (fat_pack_83(name83, packed) != 0) {
        return 0;   /* not representable in 8.3 -> cannot be present */
    }
    uint8_t ent[FAT_DIRENT_SIZE];
    int fr = fat_find_root_entry(fs, packed, ent);
    if (fr == -4) {
        return -4;
    }
    return fr;   /* 1 found, 0 not */
}

/* ======================================================================== *
 *  G-E write path — create a new file in the root directory.
 *
 *  Commit order is deliberate (rule 7, crash-safety): data first, then the FAT
 *  chain in every FAT copy, then the directory entry LAST. Until the directory
 *  entry lands the file does not exist to any reader, so an interruption can only
 *  ever leak an unreferenced cluster chain — never leave a directory entry that
 *  points at unwritten data. Every sector write goes through block_write, which
 *  chunks to the ATA driver; that driver issues a CACHE FLUSH per write, so the
 *  bytes are on the backing store (and visible to the host mtools cross-check)
 *  before the file's creation is reported done.
 * ======================================================================== */

/* Write `value` into `cluster`'s FAT entry in ALL num_fats copies (read-modify-
 * write of just the single sector holding the entry, per copy — never the whole
 * FAT). Keeping every copy identical is what makes the on-disk FAT pass an
 * independent checker. Returns 0, or -4 on a block read/write error. */
static int fat16_write_fat_entry(struct fat_fs *fs, uint32_t cluster, uint16_t value)
{
    const struct fat_bpb_info *b = &fs->bpb;
    for (uint8_t copy = 0; copy < b->num_fats; copy++) {
        uint32_t lba = fat16_entry_sector_in_copy(b, copy, cluster);
        if (block_read(fs->bd, lba, 1, g_fat_sec) != 0) {
            return -4;
        }
        fat16_put_entry_in_sector(b, g_fat_sec, cluster, value);
        if (block_write(fs->bd, lba, 1, g_fat_sec) != 0) {
            return -4;
        }
    }
    return 0;
}

/* Collect the first `need` FREE data clusters into `out` WITHOUT committing them
 * (a single scan of FAT copy 0; the copies are kept in sync so copy 0 is
 * authoritative). No entry is modified, so a shortfall leaves the FAT untouched.
 * Reads each FAT sector at most once (rule 5). Returns 0 if `need` were found,
 * -30 if the volume has fewer free clusters, -4 on a block read error. `need`
 * must be > 0. */
static int fat16_find_free_clusters(struct fat_fs *fs, uint32_t *out, uint32_t need)
{
    const struct fat_bpb_info *b = &fs->bpb;
    uint32_t found       = 0;
    uint32_t last_cluster = b->count_of_clusters + 1u; /* highest valid cluster no. */
    uint32_t cached_sec   = 0xFFFFFFFFu;

    for (uint32_t c = 2u; c <= last_cluster && found < need; c++) {
        uint32_t sec = fat16_entry_sector(b, c);
        if (sec != cached_sec) {
            if (block_read(fs->bd, sec, 1, g_fat_sec) != 0) {
                return -4;
            }
            cached_sec = sec;
        }
        if (fat16_entry_in_sector(b, g_fat_sec, c) == FAT16_FREE) {
            out[found++] = c;
        }
    }
    return (found == need) ? 0 : -30;
}

int fat_create_file(struct fat_fs *fs, const char *name83,
                    const void *data, uint32_t size)
{
    const struct fat_bpb_info *b = &fs->bpb;

    uint8_t packed[11];
    if (fat_pack_83(name83, packed) != 0) {
        return -1;   /* name is not representable in 8.3 */
    }

    /* 1. Must not already exist. */
    uint8_t ent[FAT_DIRENT_SIZE];
    int fr = fat_find_root_entry(fs, packed, ent);
    if (fr == -4) {
        return -4;
    }
    if (fr == 1) {
        return -31;  /* a file of that name already exists (create-only) */
    }

    /* 2. Find a free root-directory slot up front, so a full directory fails
     *    before anything is written. mformat zero-fills the root region, so the
     *    slot after the last used entry is 0x00 (END) and stays END afterward. */
    uint32_t slot_lba = 0, slot_off = 0;
    int have_slot = 0;
    for (uint32_t s = 0; s < b->root_dir_sectors && !have_slot; s++) {
        if (block_read(fs->bd, b->root_dir_start_lba + s, 1, g_dir_sec) != 0) {
            return -4;
        }
        for (uint32_t o = 0; o < 512u; o += FAT_DIRENT_SIZE) {
            if (fat_dirent_is_free_slot(g_dir_sec + o)) {
                slot_lba  = b->root_dir_start_lba + s;
                slot_off  = o;
                have_slot = 1;
                break;
            }
        }
    }
    if (!have_slot) {
        return -32;  /* root directory full */
    }

    /* 3. How many clusters, and reserve them (no commit yet). */
    uint32_t bpc   = 512u * b->sectors_per_cluster;
    uint32_t nclus = (size + bpc - 1u) / bpc;   /* 0 for an empty file */
    if (nclus > FAT_MAX_FILE_CLUSTERS) {
        return -33;  /* larger than this create path supports */
    }
    static uint32_t clus[FAT_MAX_FILE_CLUSTERS];
    if (nclus > 0) {
        int rc = fat16_find_free_clusters(fs, clus, nclus);
        if (rc != 0) {
            return rc;   /* -30 ENOSPC or -4 */
        }
    }

    /* 4a. Write the data clusters. Each sector is zero-filled first (through a
     *     volatile pointer so -O2 emits no memset), then the live bytes copied
     *     over, so the tail sector is padded with zeros rather than stale RAM. */
    for (uint32_t k = 0; k < nclus; k++) {
        uint32_t lba = fat_cluster_to_lba(b, clus[k]);
        for (uint8_t sc = 0; sc < b->sectors_per_cluster; sc++) {
            volatile uint8_t *z = (volatile uint8_t *)g_data_sec;
            for (uint32_t i = 0; i < 512u; i++) {
                z[i] = 0;
            }
            uint32_t off = k * bpc + (uint32_t)sc * 512u;
            if (off < size) {
                uint32_t n = size - off;
                if (n > 512u) {
                    n = 512u;
                }
                fat_copy(g_data_sec, (const uint8_t *)data + off, n);
            }
            if (block_write(fs->bd, lba + sc, 1, g_data_sec) != 0) {
                return -4;
            }
        }
    }

    /* 4b. Commit the cluster chain in every FAT copy: each cluster points to the
     *     next, the last is EOC. */
    for (uint32_t k = 0; k < nclus; k++) {
        uint16_t next = (k + 1u < nclus) ? (uint16_t)clus[k + 1u] : (uint16_t)FAT16_EOC_WRITE;
        int rc = fat16_write_fat_entry(fs, clus[k], next);
        if (rc != 0) {
            return rc;   /* -4: leaves an unreferenced chain, never a bad dirent */
        }
    }

    /* 4c. Write the directory entry LAST — the commit point. Re-read the slot
     *     sector (steps 4a/4b used the FAT/data buffers, not g_dir_sec, but a
     *     fresh read keeps this robust), set the name + fields, write it back. */
    if (block_read(fs->bd, slot_lba, 1, g_dir_sec) != 0) {
        return -4;
    }
    uint8_t *e = g_dir_sec + slot_off;
    fat_copy(e, packed, 11);   /* volatile copy of the 8.3 name (nm-clean) */
    fat_dirent_set_fields(e, FAT_ATTR_ARCHIVE,
                          (uint16_t)(nclus ? clus[0] : 0u), size);
    if (block_write(fs->bd, slot_lba, 1, g_dir_sec) != 0) {
        return -4;
    }
    return 0;
}
