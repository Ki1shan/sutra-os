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
/* One full cluster, worst case: 128 sectors x 512 bytes = 64 KiB. Sized for
 * 64 KB clusters (Phase 4 "bigger disk") so a single volume can reach ~3.9 GB
 * (65524-cluster FAT16 ceiling). The read path below guards
 * `cluster_bytes > sizeof(g_data_run)` and fails cleanly (-4), so an even
 * larger BPB is rejected, never mis-read. Note 64 KB-cluster FAT16 is
 * readable by this OS and mtools but NOT by Windows/Linux vfat mounts —
 * a deliberate, documented trade for capacity on a guest-owned disk. */
static uint8_t g_data_run[65536];
static struct fat_fs *g_data_cache_fs;
static uint32_t g_data_cache_cluster;
static int g_data_cache_valid;

/* The first reserved sector is the boot sector, so FAT16 volumes normally do
 * not have a spare journal sector.  Keep a bounded journal in the unused boot
 * code area instead.  It is deliberately a sector-sized, self-checking record:
 * data is written first, metadata is made recoverable before it is changed, and
 * mount either finishes or rolls back the recorded operation. */
#define FAT_JOURNAL_OFF       128u
#define FAT_JOURNAL_MAGIC     0x314A4653u /* "SFJ1" */
#define FAT_JOURNAL_NONE      0u
#define FAT_JOURNAL_CREATE    1u
#define FAT_JOURNAL_REPLACE   2u
#define FAT_JOURNAL_UNLINK    3u   /* permanent remove: free chain, mark slots 0xE5 */
#define FAT_JOURNAL_MOVE      4u   /* relink (rename / bin): dst entry, then free src */
#define FAT_JOURNAL_STREAM    5u   /* Phase 4: streaming create, uncapped chain (dir entry last) */
#define FAT_JOURNAL_PREPARED  1u
#define FAT_JOURNAL_DATA      2u
#define FAT_JOURNAL_FAT       3u
#define FAT_JOURNAL_DIR       4u   /* commit point: the authoritative dir entry is live */

struct fat_journal {
    uint32_t state, phase, slot_lba;
    uint16_t slot_off, old_n, new_n;
    uint8_t old_ent[FAT_DIRENT_SIZE];
    uint16_t old_chain[FAT_MAX_FILE_CLUSTERS];
    uint16_t new_chain[FAT_MAX_FILE_CLUSTERS];
    uint32_t dst_lba;   /* MOVE: destination short-entry sector (roll-back target) */
    uint16_t dst_off;   /* MOVE: destination short-entry offset within that sector  */
};

static int fat_recover(struct fat_fs *fs);
static int fat_journal_write(struct fat_fs *fs, const struct fat_journal *j);
static int fat_journal_read(struct fat_fs *fs, struct fat_journal *j);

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
    struct fat_journal pending;
    int jr = fat_journal_read(fs, &pending);
    if (jr < 0) return jr;
    if (jr > 0) {
        /* Recovery is a write, so it is subject to the same on-medium
         * SCRATCH.TAG authorization as the original mutation. */
        if (fat_file_exists(fs, "SCRATCH.TAG") != 1) return -42;
        return fat_recover(fs);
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
int fat_read_file_at_cached(struct fat_fs *fs, const char *name83,
                            uint32_t file_off, void *buf, uint32_t cap,
                            uint32_t *out_read, uint32_t *cache_offset,
                            uint32_t *cache_cluster, int *cache_valid)
{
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
    return fat_read_chain_at_cached(fs, fat_dirent_first_cluster(ent),
                                    fat_dirent_file_size(ent), file_off, buf, cap,
                                    out_read, cache_offset, cache_cluster,
                                    cache_valid);
}

/* Read from a file identified by its FIRST CLUSTER + SIZE, not by a root-directory
 * name lookup. This is the shared core: fat_read_file_at_cached does the root
 * lookup then delegates here, and the VFS reads subdirectory files by handing it
 * the (first_cluster, size) it resolved with fat_resolve. */
int fat_read_chain_at_cached(struct fat_fs *fs, uint32_t first_cluster,
                             uint32_t size, uint32_t file_off, void *buf,
                             uint32_t cap, uint32_t *out_read,
                             uint32_t *cache_offset, uint32_t *cache_cluster,
                             int *cache_valid)
{
    const struct fat_bpb_info *b = &fs->bpb;
    *out_read = 0;

    if (file_off >= size) {
        return 0;    /* at/after EOF -> 0 bytes, success (not an error) */
    }
    uint32_t want = size - file_off;
    if (want > cap) {
        want = cap;  /* clamp to the caller's buffer */
    }

    uint32_t bpc     = 512u * b->sectors_per_cluster;
    uint32_t cluster = first_cluster;
    uint32_t skip    = file_off / bpc;   /* whole clusters before the landing one */
    uint32_t guard   = 0;
    uint32_t cached_sec = 0xFFFFFFFFu;

    /* Advance to the cluster containing file_off. The chain must NOT end before
     * we get there: file_off < size, so a short chain here means a corrupt FAT. */
    int resume = cache_offset && cache_cluster && cache_valid &&
                 *cache_valid && *cache_offset == file_off;
    if (resume) {
        cluster = *cache_cluster;
    }
    for (uint32_t i = 0; !resume && i < skip; i++) {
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
        uint32_t lba = fat_cluster_to_lba(b, cluster);
        uint32_t sec_off = in_clus_off;
        if (!g_data_cache_valid || g_data_cache_fs != fs ||
            g_data_cache_cluster != cluster) {
            uint32_t cluster_bytes = 512u * b->sectors_per_cluster;
            if (cluster_bytes > sizeof(g_data_run) ||
                block_read(fs->bd, lba, b->sectors_per_cluster,
                           g_data_run) != 0)
                return -4;
            g_data_cache_fs = fs;
            g_data_cache_cluster = cluster;
            g_data_cache_valid = 1;
        }
        uint32_t available = bpc - sec_off;
        uint32_t n = want - got;
        if (n > available) n = available;
        fat_copy(out + got, g_data_run + sec_off, n);
        got += n;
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
    if (cache_offset && cache_cluster && cache_valid) {
        uint32_t next_offset = file_off + got;
        if (next_offset < size && (next_offset % bpc) == 0u) {
            uint32_t sec = fat16_entry_sector(b, cluster);
            if (sec != cached_sec) {
                if (block_read(fs->bd, sec, 1, g_fat_sec) != 0) {
                    *cache_valid = 0;
                    return -4;
                }
                cached_sec = sec;
            }
            uint16_t next = fat16_entry_in_sector(b, g_fat_sec, cluster);
            if (fat16_is_eoc(next)) {
                *cache_valid = 0;
                return -3;
            }
            cluster = next;
        }
        *cache_offset = next_offset;
        *cache_cluster = cluster;
        *cache_valid = 1;
    }
    return 0;
}

int fat_read_file_at(struct fat_fs *fs, const char *name83, uint32_t file_off,
                     void *buf, uint32_t cap, uint32_t *out_read)
{
    return fat_read_file_at_cached(fs, name83, file_off, buf, cap,
                                   out_read, 0, 0, 0);
}

int fat_list_root(struct fat_fs *fs,
                  void (*cb)(void *ctx, const char *name, uint32_t size),
                  void *ctx)
{
    const struct fat_bpb_info *b = &fs->bpb;
    int visited = 0;
    struct fat_lfn_acc acc;
    fat_lfn_reset(&acc);
    for (uint32_t s = 0; s < b->root_dir_sectors; s++) {
        if (block_read(fs->bd, b->root_dir_start_lba + s, 1, g_dir_sec) != 0) {
            return -1;
        }
        for (uint32_t o = 0; o < 512u; o += FAT_DIRENT_SIZE) {
            const uint8_t *e = g_dir_sec + o;
            if (e[0] == FAT_DIRENT_END) {
                return visited;   /* directory ends here */
            }
            if (fat_dirent_is_lfn(e)) { fat_lfn_feed(&acc, e); continue; }
            if (e[0] == FAT_DIRENT_FREE) { fat_lfn_reset(&acc); continue; }
            char name[FAT_LFN_MAX + 1];
            fat_lfn_finish(&acc, e, name, sizeof name);
            if (!fat_dirent_is_regular_file(e)) {
                continue;
            }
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
 *  Phase A: read-side subdirectory traversal.
 *
 *  A directory is either the fixed FAT16 root region (dir_cluster == 0) or a
 *  cluster chain (dir_cluster >= 2). fat_dir_walk() visits every 32-byte slot in
 *  order — across root sectors, or across the chain's clusters/sectors — and calls
 *  `visit` on each. The visitor returns 0 to keep going or non-zero to stop early
 *  (that value becomes the walk's result via *out_stop). Read-only; uses only the
 *  shared g_dir_sec / g_fat_sec scratch sectors (rule 5, one sector per purpose).
 * ======================================================================== */
static int fat_dir_walk(struct fat_fs *fs, uint32_t dir_cluster,
                        int (*visit)(void *ctx, const uint8_t *e), void *ctx,
                        int *out_stop)
{
    const struct fat_bpb_info *b = &fs->bpb;
    if (out_stop) *out_stop = 0;

    if (dir_cluster == 0u) {
        /* Fixed root-directory region: a flat run of sectors, no FAT chain. */
        for (uint32_t s = 0; s < b->root_dir_sectors; s++) {
            if (block_read(fs->bd, b->root_dir_start_lba + s, 1, g_dir_sec) != 0) {
                return -4;
            }
            for (uint32_t o = 0; o < 512u; o += FAT_DIRENT_SIZE) {
                const uint8_t *e = g_dir_sec + o;
                if (e[0] == FAT_DIRENT_END) {
                    return 0;   /* end marker: no entries past here */
                }
                int r = visit(ctx, e);
                if (r != 0) { if (out_stop) *out_stop = r; return 0; }
            }
        }
        return 0;
    }

    /* Subdirectory: walk the cluster chain, sector by sector. */
    uint32_t cluster = dir_cluster;
    uint32_t guard   = 0;
    while (1) {
        if (!fat_cluster_in_range(b, cluster)) {
            return -3;
        }
        if (++guard > b->count_of_clusters + 2u) {
            return -3;   /* runaway / cyclic directory chain */
        }
        uint32_t lba = fat_cluster_to_lba(b, cluster);
        for (uint8_t sc = 0; sc < b->sectors_per_cluster; sc++) {
            if (block_read(fs->bd, lba + sc, 1, g_dir_sec) != 0) {
                return -4;
            }
            for (uint32_t o = 0; o < 512u; o += FAT_DIRENT_SIZE) {
                const uint8_t *e = g_dir_sec + o;
                if (e[0] == FAT_DIRENT_END) {
                    return 0;
                }
                int r = visit(ctx, e);
                if (r != 0) { if (out_stop) *out_stop = r; return 0; }
            }
        }
        /* Follow the chain (single FAT sector holding this entry). */
        if (block_read(fs->bd, fat16_entry_sector(b, cluster), 1, g_fat_sec) != 0) {
            return -4;
        }
        uint16_t next = fat16_entry_in_sector(b, g_fat_sec, cluster);
        if (fat16_is_eoc(next)) {
            return 0;
        }
        cluster = next;
    }
}

/* fat_dir_find: stop at the entry whose name matches `want` — by its reassembled
 * VFAT long name (case-insensitive) OR by its 8.3 short alias. LFN slots precede
 * their short entry, so the accumulator holds the long name by the time the short
 * entry is visited. */
static int fat_ci_streq(const char *a, const char *b)
{
    for (;; a++, b++) {
        char ca = *a, cb = *b;
        if (ca >= 'a' && ca <= 'z') ca = (char)(ca - 'a' + 'A');
        if (cb >= 'a' && cb <= 'z') cb = (char)(cb - 'a' + 'A');
        if (ca != cb) return 0;
        if (ca == '\0') return 1;
    }
}
struct fat_find_ctx {
    const char *want;
    uint8_t     packed[11];
    int         have_packed;
    uint8_t    *out_ent;
    struct fat_lfn_acc acc;
};
static int fat_find_visit(void *vctx, const uint8_t *e)
{
    struct fat_find_ctx *c = (struct fat_find_ctx *)vctx;
    if (fat_dirent_is_lfn(e)) { fat_lfn_feed(&c->acc, e); return 0; }
    if (e[0] == FAT_DIRENT_FREE) { fat_lfn_reset(&c->acc); return 0; }
    char longname[FAT_LFN_MAX + 1];
    int is_long = fat_lfn_finish(&c->acc, e, longname, sizeof longname);
    if (!fat_dirent_is_visible(e)) return 0;
    int match = 0;
    if (is_long && fat_ci_streq(longname, c->want)) match = 1;
    if (!match && c->have_packed && fat_dirent_name_eq(e, c->packed)) match = 1;
    if (!match && !is_long) {
        char sn[13];
        fat_dirent_format_name(e, sn);
        if (fat_ci_streq(sn, c->want)) match = 1;   /* short entry, case-insensitive */
    }
    if (match) {
        if (c->out_ent) fat_copy(c->out_ent, e, FAT_DIRENT_SIZE);
        return 1;
    }
    return 0;
}
int fat_dir_find(struct fat_fs *fs, uint32_t dir_cluster, const char *name83,
                 uint8_t out_ent[32])
{
    struct fat_find_ctx c;
    c.want        = name83;
    c.have_packed = (fat_pack_83(name83, c.packed) == 0);
    c.out_ent     = out_ent;
    fat_lfn_reset(&c.acc);
    int stop = 0;
    int rc = fat_dir_walk(fs, dir_cluster, fat_find_visit, &c, &stop);
    if (rc != 0) return rc;      /* -3 bad chain / -4 block error */
    return stop ? 1 : 0;
}

/* fat_dir_list: report every visible entry (files + subdirs) to the caller. The
 * "." and ".." self/parent links a real subdirectory carries are skipped — the UI
 * navigates via the path, so surfacing them would just be noise. */
struct fat_list_ctx {
    void (*cb)(void *ctx, const char *name, uint32_t size, int is_dir);
    void *ctx;
    int   count;
    struct fat_lfn_acc acc;   /* pending VFAT long-name run for the next short entry */
};
static int fat_list_visit(void *vctx, const uint8_t *e)
{
    struct fat_list_ctx *c = (struct fat_list_ctx *)vctx;
    if (fat_dirent_is_lfn(e)) { fat_lfn_feed(&c->acc, e); return 0; }
    if (e[0] == FAT_DIRENT_FREE) { fat_lfn_reset(&c->acc); return 0; }
    char name[FAT_LFN_MAX + 1];
    fat_lfn_finish(&c->acc, e, name, sizeof name);   /* long name, else 8.3 fallback */
    if (!fat_dirent_is_visible(e)) {
        return 0;
    }
    if (e[0] == '.') {      /* "." or ".." dot-entries */
        return 0;
    }
    c->cb(c->ctx, name, fat_dirent_file_size(e), fat_dirent_is_dir(e));
    c->count++;
    return 0;
}
int fat_dir_list(struct fat_fs *fs, uint32_t dir_cluster,
                 void (*cb)(void *ctx, const char *name, uint32_t size, int is_dir),
                 void *ctx)
{
    struct fat_list_ctx c = { cb, ctx, 0, {{0}, 0, 0, 0, 0} };
    fat_lfn_reset(&c.acc);
    int rc = fat_dir_walk(fs, dir_cluster, fat_list_visit, &c, 0);
    if (rc != 0) return rc;      /* -3 / -4 */
    return c.count;
}

/* Copy one '/'-separated component of `p` into `out` (max FAT_LFN_MAX + NUL),
 * returning the pointer just past it (at the next '/' or the terminating NUL). */
static const char *fat_path_component(const char *p, char *out)
{
    int i = 0;
    while (p[i] && p[i] != '/') {
        if (i < (int)FAT_LFN_MAX) out[i] = p[i];
        i++;
    }
    out[i < (int)FAT_LFN_MAX ? i : (int)FAT_LFN_MAX] = '\0';
    return p + i;
}

int fat_resolve(struct fat_fs *fs, const char *path_rem, int want_dir,
                uint32_t *out_cluster, uint32_t *out_size)
{
    /* Empty remainder = the mount root itself. Only meaningful for a directory. */
    if (path_rem[0] == '\0') {
        if (!want_dir) return -1;    /* the root is not a file */
        if (out_cluster) *out_cluster = 0u;
        return 0;
    }

    uint32_t dir_cluster = 0u;       /* start at the fixed root region */
    const char *p = path_rem;
    uint32_t depth = 0;

    while (1) {
        char comp[FAT_LFN_MAX + 1];
        p = fat_path_component(p, comp);
        int is_last = (*p == '\0');
        if (!is_last) {
            p++;                     /* skip the '/' */
            /* A trailing slash ("DOCS/") leaves an empty final component — treat
             * the directory named so far as the target. */
            if (*p == '\0') is_last = 1;
        }
        if (comp[0] == '\0') {
            return -1;               /* empty component (e.g. "//") */
        }
        if (++depth > FAT_MAX_PATH_DEPTH) {
            return -1;               /* too deep for the bounded walk */
        }

        uint8_t ent[FAT_DIRENT_SIZE];
        int fr = fat_dir_find(fs, dir_cluster, comp, ent);
        if (fr == -4) return -4;
        if (fr == -3) return -3;
        if (fr == 0)  return -1;     /* component not found */

        int ent_is_dir = fat_dirent_is_dir(ent);
        if (is_last) {
            if (want_dir) {
                if (!ent_is_dir) return -1;
                if (out_cluster) *out_cluster = fat_dirent_first_cluster(ent);
            } else {
                if (ent_is_dir) return -1;   /* wanted a file, got a directory */
                if (out_cluster) *out_cluster = fat_dirent_first_cluster(ent);
                if (out_size)    *out_size    = fat_dirent_file_size(ent);
            }
            return 0;
        }
        /* Non-final component must be a traversable directory. */
        if (!ent_is_dir) {
            return -1;
        }
        dir_cluster = fat_dirent_first_cluster(ent);
    }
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

/* Find ONE free cluster at or after *cursor (a hint that advances past each
 * cluster handed out), so a streaming create allocates in ~O(n) FAT reads
 * instead of re-scanning from cluster 2 on every append (which would be O(n^2)
 * for a large file — exactly the case this path exists for). Wraps once to 2 so
 * clusters freed earlier are still reused. Sets *cursor = found + 1. Returns 0
 * and *out on success, -30 if the volume is full, -4 on a block read error. */
static int fat16_find_one_free_from(struct fat_fs *fs, uint32_t *cursor, uint32_t *out)
{
    const struct fat_bpb_info *b = &fs->bpb;
    uint32_t last_cluster = b->count_of_clusters + 1u;
    uint32_t cached_sec   = 0xFFFFFFFFu;
    uint32_t start        = (*cursor < 2u) ? 2u : *cursor;
    uint32_t scanned      = 0;
    uint32_t total        = (last_cluster >= 2u) ? (last_cluster - 1u) : 0u;

    for (uint32_t c = start; scanned < total; scanned++) {
        uint32_t sec = fat16_entry_sector(b, c);
        if (sec != cached_sec) {
            if (block_read(fs->bd, sec, 1, g_fat_sec) != 0) return -4;
            cached_sec = sec;
        }
        if (fat16_entry_in_sector(b, g_fat_sec, c) == FAT16_FREE) {
            *out = c;
            /* Wrap the cursor like the scan step below: when c == last_cluster,
             * c+1 would be count_of_clusters+2 — an out-of-range cluster the next
             * call would probe and could hand out (phantom allocation past the data
             * region) while also wasting one scan iteration (spurious ENOSPC). */
            *cursor = (c >= last_cluster) ? 2u : c + 1u;
            return 0;
        }
        c = (c >= last_cluster) ? 2u : c + 1u;   /* wrap once around the volume */
    }
    return -30;
}

/* Report-only capacity of a mounted volume, in bytes. One FAT walk (sector-
 * cached like fat16_find_free_clusters) counts FAT16_FREE entries; total comes
 * straight from the parsed BPB. Cluster bytes = 512 * sectors_per_cluster,
 * matching the 512-byte-sector assumption used throughout this backend. */
int fat_statfs(struct fat_fs *fs, uint64_t *out_total, uint64_t *out_free)
{
    const struct fat_bpb_info *b = &fs->bpb;
    uint64_t cluster_bytes = 512ull * b->sectors_per_cluster;
    uint32_t last_cluster  = b->count_of_clusters + 1u;
    uint32_t cached_sec    = 0xFFFFFFFFu;
    uint64_t free_clusters = 0;

    for (uint32_t c = 2u; c <= last_cluster; c++) {
        uint32_t sec = fat16_entry_sector(b, c);
        if (sec != cached_sec) {
            if (block_read(fs->bd, sec, 1, g_fat_sec) != 0) return -4;
            cached_sec = sec;
        }
        if (fat16_entry_in_sector(b, g_fat_sec, c) == FAT16_FREE) free_clusters++;
    }
    *out_total = (uint64_t)b->count_of_clusters * cluster_bytes;
    *out_free  = free_clusters * cluster_bytes;
    return 0;
}

static uint32_t g_old_chain[FAT_MAX_FILE_CLUSTERS];
static uint32_t g_new_chain[FAT_MAX_FILE_CLUSTERS];

static int fat16_collect_chain(struct fat_fs *fs, uint32_t first,
                               uint32_t *out, uint32_t cap, uint32_t *n_out)
{
    const struct fat_bpb_info *b = &fs->bpb;
    uint32_t cluster = first;
    uint32_t n = 0u;
    while (cluster != 0u) {
        if (!fat_cluster_in_range(b, cluster) || n >= cap) {
            return -3;
        }
        out[n++] = cluster;
        if (block_read(fs->bd, fat16_entry_sector(b, cluster), 1, g_fat_sec) != 0) {
            return -4;
        }
        uint16_t next = fat16_entry_in_sector(b, g_fat_sec, cluster);
        if (fat16_is_eoc(next)) {
            break;
        }
        if (fat16_is_bad(next) || next == FAT16_FREE) {
            return -3;
        }
        cluster = next;
    }
    *n_out = n;
    return 0;
}

static int fat16_write_payload(struct fat_fs *fs, const uint32_t *clus,
                               uint32_t nclus, const void *data, uint32_t size)
{
    const struct fat_bpb_info *b = &fs->bpb;
    uint32_t bpc = 512u * b->sectors_per_cluster;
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
    return 0;
}

static int fat16_link_chain(struct fat_fs *fs, const uint32_t *clus, uint32_t nclus)
{
    for (uint32_t k = 0; k < nclus; k++) {
        uint16_t next = (k + 1u < nclus)
                      ? (uint16_t)clus[k + 1u] : (uint16_t)FAT16_EOC_WRITE;
        int rc = fat16_write_fat_entry(fs, clus[k], next);
        if (rc != 0) {
            return rc;
        }
    }
    return 0;
}

static int fat16_release_chain(struct fat_fs *fs, const uint32_t *clus, uint32_t nclus)
{
    for (uint32_t k = 0; k < nclus; k++) {
        int rc = fat16_write_fat_entry(fs, clus[k], FAT16_FREE);
        if (rc != 0) {
            return rc;
        }
    }
    return 0;
}

static int fat16_release_chain16(struct fat_fs *fs, const uint16_t *clus,
                                 uint32_t nclus)
{
    for (uint32_t k = 0; k < nclus; k++) {
        int rc = fat16_write_fat_entry(fs, clus[k], FAT16_FREE);
        if (rc != 0) {
            return rc;
        }
    }
    return 0;
}

/* Free an ENTIRE cluster chain by walking the FAT from `first`, with NO bound on
 * length and NO staging array — this is what lets a tens-of-MB file be permanently
 * erased (retires the FAT_MAX_FILE_CLUSTERS collect-then-release pattern used by
 * the small-file paths). Reads each cluster's `next` link BEFORE freeing the
 * cluster, so the walk never loses the chain. Idempotent: a cluster already FREE
 * (or EOC/bad/out-of-range) ends the walk, so re-running after a crash is safe.
 * `first == 0` (empty file) is a no-op. Guarded against a cyclic FAT. Returns 0 or
 * -4 on a block error.
 * ponytail: a crash midway frees the head clusters, then a re-walk from `first`
 * (now FREE) stops early and LEAKS the tail — reclaimable orphan clusters, never
 * data loss or corruption (identical guarantee to the old partial-release path).
 * A leak-free version needs an on-disk free bitmap; not worth it for a dev OS. */
static int fat16_free_chain_walk(struct fat_fs *fs, uint32_t first)
{
    const struct fat_bpb_info *b = &fs->bpb;
    uint32_t cluster = first;
    uint32_t guard   = 0;
    while (cluster != 0u && fat_cluster_in_range(b, cluster)) {
        if (block_read(fs->bd, fat16_entry_sector(b, cluster), 1, g_fat_sec) != 0) {
            return -4;
        }
        uint16_t next = fat16_entry_in_sector(b, g_fat_sec, cluster);
        if (fat16_write_fat_entry(fs, cluster, FAT16_FREE) != 0) return -4;
        if (fat16_is_eoc(next) || fat16_is_bad(next) || next == FAT16_FREE) break;
        if (++guard > b->count_of_clusters + 2u) break;   /* cyclic FAT: stop */
        cluster = next;
    }
    return 0;
}

static uint32_t fat_journal_crc(const uint8_t *p)
{
    uint32_t h = 2166136261u;
    for (uint32_t i = FAT_JOURNAL_OFF; i < 504u; i++) {
        h ^= p[i];
        h *= 16777619u;
    }
    return h;
}

static int fat_journal_read(struct fat_fs *fs, struct fat_journal *j)
{
    if (block_read(fs->bd, 0, 1, g_dir_sec) != 0) return -4;
    if (fat_rd32(g_dir_sec, FAT_JOURNAL_OFF) == FAT_JOURNAL_NONE) return 0;
    if (fat_rd32(g_dir_sec, FAT_JOURNAL_OFF) != FAT_JOURNAL_MAGIC ||
        fat_rd32(g_dir_sec, 504u) != fat_journal_crc(g_dir_sec)) return -40;
    j->state = fat_rd32(g_dir_sec, FAT_JOURNAL_OFF + 4u);
    j->phase = fat_rd32(g_dir_sec, FAT_JOURNAL_OFF + 8u);
    j->slot_lba = fat_rd32(g_dir_sec, FAT_JOURNAL_OFF + 12u);
    j->slot_off = fat_rd16(g_dir_sec, FAT_JOURNAL_OFF + 16u);
    j->old_n = fat_rd16(g_dir_sec, FAT_JOURNAL_OFF + 18u);
    j->new_n = fat_rd16(g_dir_sec, FAT_JOURNAL_OFF + 20u);
    if (j->old_n > FAT_MAX_FILE_CLUSTERS || j->new_n > FAT_MAX_FILE_CLUSTERS ||
        j->slot_off >= 512u || (uint32_t)j->slot_off + FAT_DIRENT_SIZE > 512u) return -40;
    for (uint32_t i = 0; i < FAT_DIRENT_SIZE; i++) j->old_ent[i] = g_dir_sec[FAT_JOURNAL_OFF + 24u + i];
    for (uint32_t i = 0; i < FAT_MAX_FILE_CLUSTERS; i++) {
        j->old_chain[i] = fat_rd16(g_dir_sec, FAT_JOURNAL_OFF + 56u + i * 2u);
        j->new_chain[i] = fat_rd16(g_dir_sec, FAT_JOURNAL_OFF + 184u + i * 2u);
    }
    j->dst_lba = fat_rd32(g_dir_sec, FAT_JOURNAL_OFF + 312u);   /* abs 440 */
    j->dst_off = fat_rd16(g_dir_sec, FAT_JOURNAL_OFF + 316u);   /* abs 444 */
    if (j->dst_off >= 512u || (uint32_t)j->dst_off + FAT_DIRENT_SIZE > 512u) {
        if (j->state == FAT_JOURNAL_MOVE) return -40;  /* MOVE requires a valid dst */
    }
    if ((j->state != FAT_JOURNAL_CREATE && j->state != FAT_JOURNAL_REPLACE &&
         j->state != FAT_JOURNAL_UNLINK && j->state != FAT_JOURNAL_MOVE &&
         j->state != FAT_JOURNAL_STREAM) ||
        j->phase < FAT_JOURNAL_PREPARED || j->phase > FAT_JOURNAL_DIR) return -40;
    return 1;
}

static int fat_journal_write(struct fat_fs *fs, const struct fat_journal *j)
{
    if (block_read(fs->bd, 0, 1, g_dir_sec) != 0) return -4;
    for (uint32_t i = FAT_JOURNAL_OFF; i < 504u; i++) g_dir_sec[i] = 0;
    fat_wr32(g_dir_sec, FAT_JOURNAL_OFF, j->state == FAT_JOURNAL_NONE ? 0u : FAT_JOURNAL_MAGIC);
    fat_wr32(g_dir_sec, FAT_JOURNAL_OFF + 4u, j->state);
    fat_wr32(g_dir_sec, FAT_JOURNAL_OFF + 8u, j->phase);
    fat_wr32(g_dir_sec, FAT_JOURNAL_OFF + 12u, j->slot_lba);
    fat_wr16(g_dir_sec, FAT_JOURNAL_OFF + 16u, j->slot_off);
    fat_wr16(g_dir_sec, FAT_JOURNAL_OFF + 18u, j->old_n);
    fat_wr16(g_dir_sec, FAT_JOURNAL_OFF + 20u, j->new_n);
    for (uint32_t i = 0; i < FAT_DIRENT_SIZE; i++) g_dir_sec[FAT_JOURNAL_OFF + 24u + i] = j->old_ent[i];
    for (uint32_t i = 0; i < FAT_MAX_FILE_CLUSTERS; i++) {
        fat_wr16(g_dir_sec, FAT_JOURNAL_OFF + 56u + i * 2u, j->old_chain[i]);
        fat_wr16(g_dir_sec, FAT_JOURNAL_OFF + 184u + i * 2u, j->new_chain[i]);
    }
    fat_wr32(g_dir_sec, FAT_JOURNAL_OFF + 312u, j->dst_lba);   /* abs 440 */
    fat_wr16(g_dir_sec, FAT_JOURNAL_OFF + 316u, j->dst_off);   /* abs 444 */
    fat_wr32(g_dir_sec, 504u, fat_journal_crc(g_dir_sec));
    return block_write(fs->bd, 0, 1, g_dir_sec);
}

static int fat_journal_clear(struct fat_fs *fs)
{
    struct fat_journal j;
    j.state = FAT_JOURNAL_NONE; j.phase = 0; j.slot_lba = 0;
    j.slot_off = j.old_n = j.new_n = 0;
    j.dst_lba = 0; j.dst_off = 0;
    for (uint32_t i = 0; i < FAT_DIRENT_SIZE; i++) j.old_ent[i] = 0;
    for (uint32_t i = 0; i < FAT_MAX_FILE_CLUSTERS; i++) j.old_chain[i] = j.new_chain[i] = 0;
    return fat_journal_write(fs, &j);
}

static int fat_mark_slot_deleted(struct fat_fs *fs, uint32_t lba, uint32_t off)
{
    if (block_read(fs->bd, lba, 1, g_dir_sec) != 0) return -4;
    g_dir_sec[off] = FAT_DIRENT_FREE;   /* 0xE5: this slot is now free/deleted */
    return block_write(fs->bd, lba, 1, g_dir_sec);
}

static int fat_recover(struct fat_fs *fs)
{
    struct fat_journal j;
    int r = fat_journal_read(fs, &j);
    if (r <= 0) return r == 0 ? 0 : r;
    if (j.state == FAT_JOURNAL_UNLINK) {
        /* Commit point = the dir entry freed (phase=DIR). Reached it: finish by
         * freeing the data chain, walking the FAT from the recorded first cluster
         * (dst_lba) — uncapped, so a large file's erase completes on recovery too.
         * Pre-commit: nothing was published — leave the file intact (at worst a
         * harmless orphan-slot or chain leak, never data loss). Either way clear. */
        if (j.phase == FAT_JOURNAL_DIR) {
            if (fat16_free_chain_walk(fs, j.dst_lba) != 0) return -41;
        }
        return fat_journal_clear(fs);
    }
    if (j.state == FAT_JOURNAL_MOVE) {
        /* Relink, no data copy. phase=DIR: dst entry is authoritative -> roll
         * FORWARD by freeing the src short slot (a transient duplicate resolves to
         * one). Pre-commit: roll BACK by freeing the half-written dst short slot. */
        if (j.phase == FAT_JOURNAL_DIR) {
            if (fat_mark_slot_deleted(fs, j.slot_lba, j.slot_off) != 0) return -41;
        } else {
            if (fat_mark_slot_deleted(fs, j.dst_lba, j.dst_off) != 0) return -41;
        }
        return fat_journal_clear(fs);
    }
    if (j.state == FAT_JOURNAL_REPLACE && j.phase == FAT_JOURNAL_DIR) {
        /* The new directory entry is committed; finish freeing the old chain. */
        if (fat16_release_chain16(fs, j.old_chain, j.old_n) != 0) return -41;
        return fat_journal_clear(fs);
    }
    if (j.state == FAT_JOURNAL_STREAM) {
        /* Streaming create never publishes the dir entry until commit, and commit
         * CLEARS the journal — so a live STREAM record means the stream was
         * interrupted: roll back fully. Restore the (free) short slot and walk-
         * free the partial chain from its recorded first cluster (dst_lba, 0 if no
         * cluster was allocated yet). The chain from dst_lba is always a valid
         * EOC-terminated run (append links each cluster after writing it), so the
         * walk frees exactly it.
         * ponytail: a crash between allocating a cluster and recording it (or its
         * head) leaks that one cluster as a reclaimable orphan — same leak class
         * the append path documents; leak-free would need an on-disk free bitmap. */
        if (block_read(fs->bd, j.slot_lba, 1, g_dir_sec) != 0) return -41;
        for (uint32_t i = 0; i < FAT_DIRENT_SIZE; i++) g_dir_sec[j.slot_off + i] = j.old_ent[i];
        if (block_write(fs->bd, j.slot_lba, 1, g_dir_sec) != 0) return -41;
        if (j.dst_lba != 0u && fat16_free_chain_walk(fs, j.dst_lba) != 0) return -41;
        return fat_journal_clear(fs);
    }
    /* Prepared/data/FAT phases have not published the directory entry.  Restore
     * the old entry and release only the new, unreferenced chain. */
    if (block_read(fs->bd, j.slot_lba, 1, g_dir_sec) != 0) return -41;
    for (uint32_t i = 0; i < FAT_DIRENT_SIZE; i++) g_dir_sec[j.slot_off + i] = j.old_ent[i];
    if (block_write(fs->bd, j.slot_lba, 1, g_dir_sec) != 0) return -41;
    if (fat16_release_chain16(fs, j.new_chain, j.new_n) != 0) return -41;
    return fat_journal_clear(fs);
}

/*
 * Map a directory traversal SLOT INDEX `di` (0-based, counted in directory order:
 * across the fixed root region for parent==0, else across the subdir cluster chain)
 * to its absolute (lba, off). Walks the FAT chain for a subdir, so a slot in the 2nd
 * or later cluster of a grown directory is addressed correctly even though those
 * clusters are not LBA-adjacent. Returns 0, -3 if `di` lies past the allocated
 * directory (chain too short), -4 block error. This is what lets an LFN run + short
 * entry SPAN a cluster boundary: each of its consecutive slots is located by index,
 * not by LBA arithmetic that would (wrongly) assume physical contiguity.
 */
static int fat_dir_slot_pos(struct fat_fs *fs, uint32_t parent_cluster,
                            uint32_t di, uint32_t *lba, uint32_t *off)
{
    const struct fat_bpb_info *b = &fs->bpb;
    const uint32_t per_sec = 512u / FAT_DIRENT_SIZE;                 /* 16 */
    if (parent_cluster == 0u) {
        if (di >= b->root_dir_sectors * per_sec) return -3;
        *lba = b->root_dir_start_lba + di / per_sec;
        *off = (di % per_sec) * FAT_DIRENT_SIZE;
        return 0;
    }
    const uint32_t per_clus = (uint32_t)b->sectors_per_cluster * per_sec;
    uint32_t ci = di / per_clus;                 /* cluster index within the chain */
    uint32_t within = di % per_clus;             /* slot index within that cluster */
    uint32_t cluster = parent_cluster, guard = 0;
    while (ci--) {
        if (!fat_cluster_in_range(b, cluster)) return -3;
        if (++guard > b->count_of_clusters + 2u) return -3;
        if (block_read(fs->bd, fat16_entry_sector(b, cluster), 1, g_fat_sec) != 0) return -4;
        uint16_t next = fat16_entry_in_sector(b, g_fat_sec, cluster);
        if (fat16_is_eoc(next)) return -3;       /* di is past the allocated chain */
        cluster = next;
    }
    if (!fat_cluster_in_range(b, cluster)) return -3;
    uint32_t clba = fat_cluster_to_lba(b, cluster);
    *lba = clba + within / per_sec;
    *off = (within % per_sec) * FAT_DIRENT_SIZE;
    return 0;
}

/*
 * Phase B / 2d: find a run of `need` CONSECUTIVE free 32-byte slots in directory
 * `parent_cluster` (0 = the fixed root region; >=2 = a subdirectory cluster chain),
 * returning the run's starting traversal slot index in *start_di. Consecutive means
 * consecutive in DIRECTORY ORDER — for a subdir the run may cross a cluster boundary
 * (fat_dir_slot_pos then addresses each slot by index), so unlike the old finder it
 * does NOT reset at cluster boundaries. 0x00 (END) counts as free and does not stop
 * the scan (a run starting at the frontier fills forward, so no written entry is ever
 * left behind a 0x00; earlier clusters of a well-formed dir carry no 0x00). Returns 1
 * found, 0 directory full (caller grows a subdir and retries), -3 bad chain, -4 block
 * error.
 */
static int fat_find_free_run(struct fat_fs *fs, uint32_t parent_cluster,
                             uint32_t need, uint32_t *start_di)
{
    const struct fat_bpb_info *b = &fs->bpb;
    uint32_t run = 0, run_start = 0, di = 0;

    if (parent_cluster == 0u) {
        for (uint32_t s = 0; s < b->root_dir_sectors; s++) {
            if (block_read(fs->bd, b->root_dir_start_lba + s, 1, g_dir_sec) != 0) {
                return -4;
            }
            for (uint32_t o = 0; o < 512u; o += FAT_DIRENT_SIZE, di++) {
                if (fat_dirent_is_free_slot(g_dir_sec + o)) {
                    if (run == 0) run_start = di;
                    if (++run >= need) { *start_di = run_start; return 1; }
                } else {
                    run = 0;
                }
            }
        }
        return 0;   /* root directory full (no run of `need` free slots) */
    }

    /* Subdirectory: walk the cluster chain in directory order. The run is tracked
     * by traversal index (di) and NOT reset at cluster boundaries, so a run may span
     * into the next cluster — fat_dir_slot_pos resolves each slot's real LBA. */
    uint32_t cluster = parent_cluster, guard = 0;
    while (1) {
        if (!fat_cluster_in_range(b, cluster)) return -3;
        if (++guard > b->count_of_clusters + 2u) return -3;   /* runaway / cyclic */
        uint32_t lba = fat_cluster_to_lba(b, cluster);
        for (uint8_t sc = 0; sc < b->sectors_per_cluster; sc++) {
            if (block_read(fs->bd, lba + sc, 1, g_dir_sec) != 0) return -4;
            for (uint32_t o = 0; o < 512u; o += FAT_DIRENT_SIZE, di++) {
                if (fat_dirent_is_free_slot(g_dir_sec + o)) {
                    if (run == 0) run_start = di;
                    if (++run >= need) { *start_di = run_start; return 1; }
                } else {
                    run = 0;
                }
            }
        }
        if (block_read(fs->bd, fat16_entry_sector(b, cluster), 1, g_fat_sec) != 0) {
            return -4;
        }
        uint16_t next = fat16_entry_in_sector(b, g_fat_sec, cluster);
        if (fat16_is_eoc(next)) {
            return 0;   /* subdirectory full — caller grows a cluster and retries */
        }
        cluster = next;
    }
}

/*
 * 2d: append one zeroed cluster to subdirectory `parent_cluster`'s chain so it can
 * hold more entries. Order matters for crash-safety: zero the new cluster's data,
 * mark it EOC in EVERY FAT copy, THEN link the old tail -> new. That order never
 * leaves a directory chain pointing at a non-EOC free cluster (no half-linked
 * corruption). The only crash window — after the new cluster is EOC but before the
 * tail is linked — leaves one unreferenced (lost) cluster that chkdsk reclaims;
 * harmless, never a fake or half name. Returns 0, -30 no free cluster, -3 bad chain,
 * -4 block error. The fixed root region (parent==0) is never grown (-32).
 *
 * ponytail: the grown cluster is not tracked in the FILE's create/replace journal;
 * an interrupted grow costs at most one lost cluster (reclaimable), not correctness.
 */
static int fat_dir_grow(struct fat_fs *fs, uint32_t parent_cluster)
{
    const struct fat_bpb_info *b = &fs->bpb;
    if (parent_cluster == 0u) return -32;   /* fixed root region: not growable */

    /* Walk to the tail (the cluster whose FAT entry is EOC). */
    uint32_t tail = parent_cluster, guard = 0;
    while (1) {
        if (!fat_cluster_in_range(b, tail)) return -3;
        if (++guard > b->count_of_clusters + 2u) return -3;
        if (block_read(fs->bd, fat16_entry_sector(b, tail), 1, g_fat_sec) != 0) return -4;
        uint16_t next = fat16_entry_in_sector(b, g_fat_sec, tail);
        if (fat16_is_eoc(next)) break;
        tail = next;
    }

    uint32_t nc = 0;
    int rc = fat16_find_free_clusters(fs, &nc, 1);
    if (rc != 0) return rc;   /* -30 ENOSPC or -4 */

    /* Zero the new cluster: every slot reads as 0x00 (END/free). */
    uint32_t lba = fat_cluster_to_lba(b, nc);
    for (uint8_t sc = 0; sc < b->sectors_per_cluster; sc++) {
        volatile uint8_t *z = (volatile uint8_t *)g_data_sec;
        for (uint32_t i = 0; i < 512u; i++) z[i] = 0;
        if (block_write(fs->bd, lba + sc, 1, g_data_sec) != 0) return -4;
    }
    /* EOC-mark the new cluster BEFORE linking it in (never a chain -> free window). */
    rc = fat16_write_fat_entry(fs, nc, (uint16_t)FAT16_EOC_WRITE);
    if (rc != 0) return rc;
    /* Link old tail -> new in every FAT copy: the directory is now one cluster bigger. */
    rc = fat16_write_fat_entry(fs, tail, (uint16_t)nc);
    if (rc != 0) return rc;
    return 0;
}

/* ---- VFAT long-name (LFN) write helpers -------------------------------------
 * A name that does not fit 8.3 is stored as N preceding LFN slots (attr 0x0F, 13
 * UCS-2 units each, physically first, high-seq to low-seq, 0x40 on the first) that
 * key to a hidden unique 8.3 "alias" via a 1-byte checksum. Read reassembly is
 * proven (fat_lfn_* in fat.h + test_fat.c); this is the inverse for writes. */

/* Upper-case + map to a legal 8.3 body character; anything else -> '_'. */
static char fat_alias_char(char c)
{
    if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_') {
        return c;
    }
    return '_';
}

/* Does 8.3 name `packed` already name a visible entry (file OR subdir) in this
 * directory? 1 taken, 0 free, -3 bad chain, -4 block error. Used for alias
 * uniqueness (must not collide with any existing short name, LFN slots skipped). */
static int fat_name83_taken(struct fat_fs *fs, uint32_t parent_cluster,
                            const uint8_t packed[11])
{
    const struct fat_bpb_info *b = &fs->bpb;
    if (parent_cluster == 0u) {
        for (uint32_t s = 0; s < b->root_dir_sectors; s++) {
            if (block_read(fs->bd, b->root_dir_start_lba + s, 1, g_dir_sec) != 0) return -4;
            for (uint32_t o = 0; o < 512u; o += FAT_DIRENT_SIZE) {
                const uint8_t *e = g_dir_sec + o;
                if (e[0] == FAT_DIRENT_END) return 0;
                if (e[0] == FAT_DIRENT_FREE || fat_dirent_is_lfn(e)) continue;
                if (fat_dirent_name_eq(e, packed)) return 1;
            }
        }
        return 0;
    }
    uint32_t cluster = parent_cluster, guard = 0;
    while (1) {
        if (!fat_cluster_in_range(b, cluster)) return -3;
        if (++guard > b->count_of_clusters + 2u) return -3;
        uint32_t lba = fat_cluster_to_lba(b, cluster);
        for (uint8_t sc = 0; sc < b->sectors_per_cluster; sc++) {
            if (block_read(fs->bd, lba + sc, 1, g_dir_sec) != 0) return -4;
            for (uint32_t o = 0; o < 512u; o += FAT_DIRENT_SIZE) {
                const uint8_t *e = g_dir_sec + o;
                if (e[0] == FAT_DIRENT_END) return 0;
                if (e[0] == FAT_DIRENT_FREE || fat_dirent_is_lfn(e)) continue;
                if (fat_dirent_name_eq(e, packed)) return 1;
            }
        }
        if (block_read(fs->bd, fat16_entry_sector(b, cluster), 1, g_fat_sec) != 0) return -4;
        uint16_t next = fat16_entry_in_sector(b, g_fat_sec, cluster);
        if (fat16_is_eoc(next)) return 0;
        cluster = next;
    }
}

/* Derive a unique 8.3 alias for `longname` in directory `parent_cluster` into
 * out11 (space-padded, the on-disk short-name form). Basis = up to 8 legal body
 * chars + up to 3 ext chars (split at the last '.'), then a "~N" numeric tail
 * grown until the alias is free. Returns 0, -4 on I/O, -32 if no tail is unique
 * (absurd). */
static int fat_gen_alias(struct fat_fs *fs, uint32_t parent_cluster,
                         const char *longname, uint8_t out11[11])
{
    int last_dot = -1, len = 0;
    for (len = 0; longname[len]; len++) {
        if (longname[len] == '.') last_dot = len;
    }
    int base_end = (last_dot > 0) ? last_dot : len;   /* leading dot -> no ext */

    char base8[8]; int base_len = 0;
    for (int i = 0; i < base_end && base_len < 8; i++) {
        char c = longname[i];
        if (c == ' ' || c == '.') continue;           /* strip spaces / embedded dots */
        base8[base_len++] = fat_alias_char(c);
    }
    if (base_len == 0) base8[base_len++] = '_';        /* never an empty basis */

    char ext3[3]; int ext_len = 0;
    if (last_dot > 0) {
        for (int i = last_dot + 1; longname[i] && ext_len < 3; i++) {
            char c = longname[i];
            if (c == ' ' || c == '.') continue;
            ext3[ext_len++] = fat_alias_char(c);
        }
    }

    for (uint32_t n = 1; n <= 999999u; n++) {
        char num[7]; int nd = 0;
        uint32_t t = n;
        char rev[7]; int ri = 0;
        do { rev[ri++] = (char)('0' + (int)(t % 10u)); t /= 10u; } while (t);
        for (int k = ri - 1; k >= 0; k--) num[nd++] = rev[k];

        int keep = 8 - 1 - nd;                          /* base chars + '~' + digits <= 8 */
        if (keep < 1) keep = 1;
        if (keep > base_len) keep = base_len;

        for (int k = 0; k < 11; k++) out11[k] = ' ';
        int p = 0;
        for (int k = 0; k < keep; k++) out11[p++] = (uint8_t)base8[k];
        out11[p++] = '~';
        for (int k = 0; k < nd; k++)  out11[p++] = (uint8_t)num[k];
        for (int k = 0; k < ext_len; k++) out11[8 + k] = (uint8_t)ext3[k];

        int taken = fat_name83_taken(fs, parent_cluster, out11);
        if (taken == -4 || taken == -3) return -4;
        if (taken == 0) return 0;                       /* unique */
    }
    return -32;
}

/* Write the `nslots` LFN entries that precede a short entry, occupying directory
 * traversal slots `start_di .. start_di+nslots-1` in `parent_cluster` (each located
 * by fat_dir_slot_pos, so the run MAY cross a cluster boundary in a subdir). Run slot
 * i carries logical sequence (nslots - i); the first (i==0) gets the 0x40 last-logical
 * bit. The short/alias entry is NOT written here — it is the journalled commit point
 * the caller writes last, at slot start_di+nslots. `cksum` is the LFN checksum of the
 * alias's 11 bytes. Returns 0, -3 bad chain, -4 block error.
 *
 * ponytail: a crash between this run and the short-entry commit leaks up to nslots
 * orphan LFN slots (attr 0x0F — skipped on read, not reclaimed by the free-slot
 * scan). The journal restores/frees the FILE, not the run; full run journalling is
 * later work. Harmless (never a fake or half name), just not space-reclaimed. */
static int fat_write_lfn_slots(struct fat_fs *fs, uint32_t parent_cluster,
                               uint32_t start_di, uint32_t nslots,
                               const char *longname, uint8_t cksum)
{
    uint32_t len = 0; while (longname[len]) len++;
    for (uint32_t i = 0; i < nslots; i++) {
        int seq = (int)(nslots - i);                    /* physical i=0 -> highest seq */
        uint32_t base = (uint32_t)(seq - 1) * FAT_LFN_PER_SLOT;
        uint16_t chars[13];
        for (int k = 0; k < 13; k++) {
            uint32_t idx = base + (uint32_t)k;
            if (idx < len)       chars[k] = (uint16_t)(uint8_t)longname[idx];
            else if (idx == len) chars[k] = 0x0000u;    /* NUL terminator */
            else                 chars[k] = 0xFFFFu;    /* padding past terminator */
        }
        uint32_t lba = 0, off = 0;
        int pr = fat_dir_slot_pos(fs, parent_cluster, start_di + i, &lba, &off);
        if (pr != 0) return pr;                         /* -3 / -4 */
        if (block_read(fs->bd, lba, 1, g_dir_sec) != 0) return -4;
        uint8_t *e = g_dir_sec + off;
        for (uint32_t k = 0; k < FAT_DIRENT_SIZE; k++) e[k] = 0;
        e[0]  = (uint8_t)(seq | ((i == 0) ? 0x40 : 0));
        e[11] = FAT_ATTR_LFN;
        e[13] = cksum;
        fat_lfn_put_chars(e, chars);
        if (block_write(fs->bd, lba, 1, g_dir_sec) != 0) return -4;
    }
    return 0;
}


/*
 * Phase B core: create a regular file `name83` with `size` bytes from `data` in
 * directory `parent_cluster` (0 = root). fat_create_file is the parent==0
 * wrapper, so the proven root path is unchanged; a subdirectory create takes the
 * SAME journalled commit order (data -> FAT -> dir entry last) with the slot
 * addressed by (lba,off). Same return codes as fat_create_file.
 */
static int fat_create_at(struct fat_fs *fs, uint32_t parent_cluster,
                         const char *name83, const void *data, uint32_t size)
{
    const struct fat_bpb_info *b = &fs->bpb;
    g_data_cache_valid = 0;
    int auth = fat_file_exists(fs, "SCRATCH.TAG");
    if (auth != 1) return auth == -4 ? -4 : -34;

    uint8_t packed[11];
    uint32_t nlfn = 0;                     /* LFN slots preceding the short entry */
    int is_lfn = (fat_pack_83(name83, packed) != 0);
    if (is_lfn) {
        /* Not 8.3 representable -> store a long name. Generate a unique hidden 8.3
         * alias (into `packed`) and count the LFN slots the long name needs. */
        uint32_t nlen = 0; while (name83[nlen]) nlen++;
        if (nlen == 0 || nlen > FAT_LFN_MAX) return -1;
        int ga = fat_gen_alias(fs, parent_cluster, name83, packed);
        if (ga != 0) return ga;            /* -4 I/O, -32 no unique alias */
        nlfn = (nlen + FAT_LFN_PER_SLOT - 1u) / FAT_LFN_PER_SLOT;   /* ceil */
    }

    /* 1. Must not already exist in the target directory (file OR subdir). For a
     *    long name, match on the long name itself (the alias is unique already). */
    if (is_lfn) {
        int fr = fat_dir_find(fs, parent_cluster, name83, 0);
        if (fr == -4 || fr == -3) return -4;
        if (fr == 1)  return -31;
    } else if (parent_cluster == 0u) {
        uint8_t ent[FAT_DIRENT_SIZE];
        int fr = fat_find_root_entry(fs, packed, ent);
        if (fr == -4) {
            return -4;
        }
        if (fr == 1) {
            return -31;  /* already exists (create-only) */
        }
    } else {
        int fr = fat_dir_find(fs, parent_cluster, name83, 0);
        if (fr == -4) return -4;
        if (fr == -3) return -4;   /* bad chain surfaces as I/O */
        if (fr == 1)  return -31;
    }

    /* 2. Find a contiguous run of (nlfn + 1) free slots up front — nlfn LFN slots
     *    then the short entry. For a subdirectory, if the chain has no such run,
     *    grow it by a cluster and retry (need = nlfn+1 <= 21, a fresh 16-slot cluster
     *    plus the tail's free slots always suffices within 2 growths). 8.3 names need
     *    just one slot (nlfn==0), the proven single-slot path. */
    uint32_t start_di = 0;
    int fs_rc;
    for (uint32_t attempt = 0; ; attempt++) {
        fs_rc = fat_find_free_run(fs, parent_cluster, nlfn + 1u, &start_di);
        if (fs_rc == -4 || fs_rc == -3) return -4;
        if (fs_rc == 1) break;
        /* fs_rc == 0: directory full. Root is not growable; a subdir grows once. */
        if (parent_cluster == 0u || attempt >= 3u) return -32;
        int gr = fat_dir_grow(fs, parent_cluster);
        if (gr != 0) return (gr == -30) ? -30 : -4;   /* ENOSPC or I/O */
    }
    /* Resolve the short entry's slot (di = start_di + nlfn) to an absolute address
     * via the chain-aware mapper — the run may span a cluster boundary in a subdir. */
    uint32_t slot_lba = 0, slot_off = 0;
    {
        int pr = fat_dir_slot_pos(fs, parent_cluster, start_di + nlfn, &slot_lba, &slot_off);
        if (pr != 0) return -4;
    }
    /* The journal needs the OLD short-slot bytes now (free/END here). */
    if (block_read(fs->bd, slot_lba, 1, g_dir_sec) != 0) {
        return -4;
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

    struct fat_journal j;
    j.state = FAT_JOURNAL_CREATE; j.phase = FAT_JOURNAL_PREPARED;
    j.slot_lba = slot_lba; j.slot_off = (uint16_t)slot_off;
    j.old_n = 0; j.new_n = (uint16_t)nclus;
    for (uint32_t i = 0; i < FAT_DIRENT_SIZE; i++) j.old_ent[i] = g_dir_sec[slot_off + i];
    for (uint32_t i = 0; i < FAT_MAX_FILE_CLUSTERS; i++) {
        j.old_chain[i] = 0;
        j.new_chain[i] = (uint16_t)(i < nclus ? clus[i] : 0);
    }
    if (fat_journal_write(fs, &j) != 0) return -4;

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
        j.phase = FAT_JOURNAL_DATA;
        if (fat_journal_write(fs, &j) != 0) return -4;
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
    j.phase = FAT_JOURNAL_FAT;
    if (fat_journal_write(fs, &j) != 0) return -4;

    /* 4c. Write the LFN slots (if any) that precede the short entry, keyed to the
     *     alias checksum. These land before the commit point; an interrupted create
     *     leaks them harmlessly (see fat_write_lfn_slots). */
    if (nlfn > 0) {
        uint8_t cksum = fat_lfn_checksum(packed);
        int lr = fat_write_lfn_slots(fs, parent_cluster, start_di, nlfn, name83, cksum);
        if (lr != 0) return (lr == -4) ? -4 : -3;   /* -3/-4 */
    }

    /* 4d. Write the directory entry LAST — the commit point. Re-read the slot
     *     sector (steps 4a/4b used the FAT/data buffers, not g_dir_sec, but a
     *     fresh read keeps this robust), set the (alias) name + fields, write it. */
    if (block_read(fs->bd, slot_lba, 1, g_dir_sec) != 0) {
        return -4;
    }
    uint8_t *e = g_dir_sec + slot_off;
    fat_copy(e, packed, 11);   /* volatile copy of the 8.3 (alias) name (nm-clean) */
    fat_dirent_set_fields(e, FAT_ATTR_ARCHIVE,
                          (uint16_t)(nclus ? clus[0] : 0u), size);
    if (block_write(fs->bd, slot_lba, 1, g_dir_sec) != 0) {
        return -4;
    }
    if (fat_journal_clear(fs) != 0) return -4;
    return 0;
}

/* Root-directory create (unchanged public contract): the parent==0 case of
 * fat_create_at. The proven G-E boot self-test drives exactly this path. */
int fat_create_file(struct fat_fs *fs, const char *name83,
                    const void *data, uint32_t size)
{
    return fat_create_at(fs, 0u, name83, data, size);
}

/* ---- Phase 4: streaming create (uncapped file size) --------------------------
 * One file at a time (single static context, matching the VFS single writer).
 * The chain is built cluster-by-cluster; the dir entry is written LAST (commit),
 * so an interrupted stream rolls back on the next mount (see fat_recover STREAM).
 * Reuses the create path's helpers/ordering — only the payload is fed in chunks
 * rather than staged whole, which is what lifts FAT_MAX_FILE_CLUSTERS for writes.
 */
static int fat_resolve_parent(struct fat_fs *fs, const char *path_rem,
                              uint32_t *parent_cluster, const char **leaf);

static struct {
    struct fat_fs *fs;
    uint32_t parent_cluster;
    uint32_t start_di, nlfn;     /* reserved slot run: nlfn LFN slots + short entry */
    uint32_t slot_lba, slot_off; /* absolute address of the short entry             */
    uint8_t  packed[11];         /* 8.3 (alias) name for the short entry             */
    uint8_t  cksum;              /* LFN checksum of `packed`                         */
    char     name[FAT_LFN_MAX + 1]; /* long name (own copy; caller's buffer may move)*/
    uint32_t first_cluster;      /* head of the data chain (0 until first append)    */
    uint32_t last_cluster;       /* tail, for linking the next cluster               */
    uint32_t size;               /* bytes appended so far                            */
    uint32_t free_cursor;        /* next-free allocation hint (keeps append ~O(n))   */
    int      active;
} g_stream;

static int fat_stream_begin_at(struct fat_fs *fs, uint32_t parent_cluster,
                               const char *name83)
{
    const struct fat_bpb_info *b = &fs->bpb;
    if (g_stream.active) return -31;   /* one stream at a time (busy)              */
    g_data_cache_valid = 0;
    int auth = fat_file_exists(fs, "SCRATCH.TAG");
    if (auth != 1) return auth == -4 ? -4 : -34;

    uint8_t packed[11];
    uint32_t nlfn = 0;
    int is_lfn = (fat_pack_83(name83, packed) != 0);
    if (is_lfn) {
        uint32_t nlen = 0; while (name83[nlen]) nlen++;
        if (nlen == 0 || nlen > FAT_LFN_MAX) return -1;
        int ga = fat_gen_alias(fs, parent_cluster, name83, packed);
        if (ga != 0) return ga;                        /* -4 I/O, -32 no alias */
        nlfn = (nlen + FAT_LFN_PER_SLOT - 1u) / FAT_LFN_PER_SLOT;
    }

    /* Must not already exist. */
    if (is_lfn || parent_cluster != 0u) {
        int fr = fat_dir_find(fs, parent_cluster, name83, 0);
        if (fr == -4 || fr == -3) return -4;
        if (fr == 1) return -31;
    } else {
        uint8_t ent[FAT_DIRENT_SIZE];
        int fr = fat_find_root_entry(fs, packed, ent);
        if (fr == -4) return -4;
        if (fr == 1) return -31;
    }

    /* Reserve the (nlfn+1)-slot run, growing a subdir if needed (same as create). */
    uint32_t start_di = 0;
    for (uint32_t attempt = 0; ; attempt++) {
        int fs_rc = fat_find_free_run(fs, parent_cluster, nlfn + 1u, &start_di);
        if (fs_rc == -4 || fs_rc == -3) return -4;
        if (fs_rc == 1) break;
        if (parent_cluster == 0u || attempt >= 3u) return -32;
        int gr = fat_dir_grow(fs, parent_cluster);
        if (gr != 0) return (gr == -30) ? -30 : -4;
    }
    uint32_t slot_lba = 0, slot_off = 0;
    if (fat_dir_slot_pos(fs, parent_cluster, start_di + nlfn, &slot_lba, &slot_off) != 0) {
        return -4;
    }
    if (block_read(fs->bd, slot_lba, 1, g_dir_sec) != 0) return -4;

    /* Open the journal: STREAM/PREPARED, no chain recorded yet (dst_lba set on the
     * first append). old_ent = the current free/END bytes at the slot, so rollback
     * restores it exactly. */
    struct fat_journal j;
    j.state = FAT_JOURNAL_STREAM; j.phase = FAT_JOURNAL_PREPARED;
    j.slot_lba = slot_lba; j.slot_off = (uint16_t)slot_off;
    j.old_n = 0; j.new_n = 0;
    for (uint32_t i = 0; i < FAT_DIRENT_SIZE; i++) j.old_ent[i] = g_dir_sec[slot_off + i];
    for (uint32_t i = 0; i < FAT_MAX_FILE_CLUSTERS; i++) j.old_chain[i] = j.new_chain[i] = 0;
    j.dst_lba = 0; j.dst_off = 0;
    if (fat_journal_write(fs, &j) != 0) return -4;

    g_stream.fs = fs;
    g_stream.parent_cluster = parent_cluster;
    g_stream.start_di = start_di;
    g_stream.nlfn = nlfn;
    g_stream.slot_lba = slot_lba;
    g_stream.slot_off = slot_off;
    for (uint32_t i = 0; i < 11u; i++) g_stream.packed[i] = packed[i];
    g_stream.cksum = fat_lfn_checksum(packed);
    { uint32_t i = 0; for (; i < FAT_LFN_MAX && name83[i]; i++) g_stream.name[i] = name83[i];
      g_stream.name[i] = '\0'; }
    g_stream.first_cluster = 0;
    g_stream.last_cluster = 0;
    g_stream.size = 0;
    g_stream.free_cursor = 2u;
    g_stream.active = 1;
    (void)b;
    return 0;
}

int fat_stream_begin(struct fat_fs *fs, const char *name83)
{
    return fat_stream_begin_at(fs, 0u, name83);
}

int fat_stream_begin_path(struct fat_fs *fs, const char *path_rem)
{
    uint32_t parent_cluster = 0;
    const char *leaf = 0;
    int rc = fat_resolve_parent(fs, path_rem, &parent_cluster, &leaf);
    if (rc != 0) return rc == -3 ? -4 : rc;
    return fat_stream_begin_at(fs, parent_cluster, leaf);
}

uint32_t fat_stream_cluster_bytes(struct fat_fs *fs)
{
    return 512u * fs->bpb.sectors_per_cluster;
}

/* Append ONE cluster of `len` bytes (len <= bpc; a short final chunk is padded
 * with zeros). Allocate a free cluster, write the data, mark it EOC, then link
 * the previous tail to it — so the chain from first_cluster is always a valid
 * EOC-terminated run (rollback/recovery walk-frees exactly it). */
int fat_stream_append(struct fat_fs *fs, const void *cluster_data, uint32_t len)
{
    const struct fat_bpb_info *b = &fs->bpb;
    if (!g_stream.active || g_stream.fs != fs) return -4;
    uint32_t bpc = 512u * b->sectors_per_cluster;
    if (len == 0u || len > bpc) return -4;

    uint32_t nc = 0;
    int fr = fat16_find_one_free_from(fs, &g_stream.free_cursor, &nc);
    if (fr != 0) return fr;   /* -30 ENOSPC or -4 */

    /* Write the cluster's sectors: live bytes then zero pad (volatile store so
     * -O2 keeps the pad, matching the create path). */
    uint32_t lba = fat_cluster_to_lba(b, nc);
    for (uint8_t sc = 0; sc < b->sectors_per_cluster; sc++) {
        volatile uint8_t *z = (volatile uint8_t *)g_data_sec;
        for (uint32_t i = 0; i < 512u; i++) z[i] = 0;
        uint32_t off = (uint32_t)sc * 512u;
        if (off < len) {
            uint32_t n = len - off;
            if (n > 512u) n = 512u;
            fat_copy(g_data_sec, (const uint8_t *)cluster_data + off, n);
        }
        if (block_write(fs->bd, lba + sc, 1, g_data_sec) != 0) return -4;
    }
    /* Mark the new cluster EOC BEFORE linking, so it is never a dangling link. */
    if (fat16_write_fat_entry(fs, nc, (uint16_t)FAT16_EOC_WRITE) != 0) return -4;

    if (g_stream.first_cluster == 0u) {
        g_stream.first_cluster = nc;
        /* Record the head so a crash mid-stream can walk-free the chain. */
        struct fat_journal j;
        if (fat_journal_read(fs, &j) != 1) return -4;
        j.dst_lba = nc;
        if (fat_journal_write(fs, &j) != 0) return -4;
    } else {
        if (fat16_write_fat_entry(fs, g_stream.last_cluster, (uint16_t)nc) != 0) return -4;
    }
    g_stream.last_cluster = nc;
    g_stream.size += len;
    return 0;
}

/* Commit: write the LFN slots (if any) then the short dir entry with the final
 * first_cluster + size (the commit point), then clear the journal. */
int fat_stream_commit(struct fat_fs *fs)
{
    if (!g_stream.active || g_stream.fs != fs) return -4;

    if (g_stream.nlfn > 0) {
        int lr = fat_write_lfn_slots(fs, g_stream.parent_cluster, g_stream.start_di,
                                     g_stream.nlfn, g_stream.name, g_stream.cksum);
        if (lr != 0) { g_stream.active = 0; return (lr == -4) ? -4 : -3; }
    }
    if (block_read(fs->bd, g_stream.slot_lba, 1, g_dir_sec) != 0) { g_stream.active = 0; return -4; }
    uint8_t *e = g_dir_sec + g_stream.slot_off;
    fat_copy(e, g_stream.packed, 11);
    fat_dirent_set_fields(e, FAT_ATTR_ARCHIVE,
                          (uint16_t)g_stream.first_cluster, g_stream.size);
    if (block_write(fs->bd, g_stream.slot_lba, 1, g_dir_sec) != 0) { g_stream.active = 0; return -4; }
    int cr = fat_journal_clear(fs);
    g_stream.active = 0;
    return cr != 0 ? -4 : 0;
}

/* Abort: discard an open stream — restore the free slot and walk-free the partial
 * chain, then clear the journal (identical effect to a crash + recovery). */
int fat_stream_abort(struct fat_fs *fs)
{
    if (!g_stream.active || g_stream.fs != fs) return 0;
    g_stream.active = 0;
    if (block_read(fs->bd, g_stream.slot_lba, 1, g_dir_sec) != 0) return -4;
    for (uint32_t i = 0; i < FAT_DIRENT_SIZE; i++)
        g_dir_sec[g_stream.slot_off + i] = 0;   /* leave the slot free/END */
    if (block_write(fs->bd, g_stream.slot_lba, 1, g_dir_sec) != 0) return -4;
    if (g_stream.first_cluster != 0u &&
        fat16_free_chain_walk(fs, g_stream.first_cluster) != 0) return -4;
    return fat_journal_clear(fs) != 0 ? -4 : 0;
}

/* Dual-mode: locate the regular-file entry named `name83` in directory
 * `parent_cluster` (0 = fixed root region, else a subdir cluster chain), matching
 * either its VFAT long name (case-insensitive) or its 8.3 alias/short name. On a
 * match copies the 32-byte SHORT entry to out_ent and returns its slot location in
 * slot_lba and slot_off. Returns 1 found, 0 not present, -3 bad chain, -4 block
 * error. Mirrors fat_find_free_slot's traversal (so it works in a subdirectory) and
 * accumulates the preceding LFN slots the same way fat_dir_find does. */
static int fat_find_entry_slot(struct fat_fs *fs, uint32_t parent_cluster,
                               const char *name83, uint8_t out_ent[32],
                               uint32_t *slot_lba, uint32_t *slot_off)
{
    const struct fat_bpb_info *b = &fs->bpb;
    uint8_t packed[11];
    int have_packed = (fat_pack_83(name83, packed) == 0);
    struct fat_lfn_acc acc;
    fat_lfn_reset(&acc);

    if (parent_cluster == 0u) {
        for (uint32_t s = 0; s < b->root_dir_sectors; s++) {
            if (block_read(fs->bd, b->root_dir_start_lba + s, 1, g_dir_sec) != 0) {
                return -4;
            }
            for (uint32_t o = 0; o < 512u; o += FAT_DIRENT_SIZE) {
                const uint8_t *e = g_dir_sec + o;
                if (e[0] == FAT_DIRENT_END) return 0;
                if (fat_dirent_is_lfn(e)) { fat_lfn_feed(&acc, e); continue; }
                if (e[0] == FAT_DIRENT_FREE) { fat_lfn_reset(&acc); continue; }
                char longname[FAT_LFN_MAX + 1];
                int is_long = fat_lfn_finish(&acc, e, longname, sizeof longname);
                if (!fat_dirent_is_regular_file(e)) continue;
                int match = (is_long && fat_ci_streq(longname, name83)) ||
                            (have_packed && fat_dirent_name_eq(e, packed));
                if (match) {
                    fat_copy(out_ent, e, FAT_DIRENT_SIZE);
                    *slot_lba = b->root_dir_start_lba + s;
                    *slot_off = o;
                    return 1;
                }
            }
        }
        return 0;
    }
    uint32_t cluster = parent_cluster, guard = 0;
    while (1) {
        if (!fat_cluster_in_range(b, cluster)) return -3;
        if (++guard > b->count_of_clusters + 2u) return -3;
        uint32_t lba = fat_cluster_to_lba(b, cluster);
        for (uint8_t sc = 0; sc < b->sectors_per_cluster; sc++) {
            if (block_read(fs->bd, lba + sc, 1, g_dir_sec) != 0) return -4;
            for (uint32_t o = 0; o < 512u; o += FAT_DIRENT_SIZE) {
                const uint8_t *e = g_dir_sec + o;
                if (e[0] == FAT_DIRENT_END) return 0;
                if (fat_dirent_is_lfn(e)) { fat_lfn_feed(&acc, e); continue; }
                if (e[0] == FAT_DIRENT_FREE) { fat_lfn_reset(&acc); continue; }
                char longname[FAT_LFN_MAX + 1];
                int is_long = fat_lfn_finish(&acc, e, longname, sizeof longname);
                if (!fat_dirent_is_regular_file(e)) continue;
                int match = (is_long && fat_ci_streq(longname, name83)) ||
                            (have_packed && fat_dirent_name_eq(e, packed));
                if (match) {
                    fat_copy(out_ent, e, FAT_DIRENT_SIZE);
                    *slot_lba = lba + sc;
                    *slot_off = o;
                    return 1;
                }
            }
        }
        if (block_read(fs->bd, fat16_entry_sector(b, cluster), 1, g_fat_sec) != 0) return -4;
        uint16_t next = fat16_entry_in_sector(b, g_fat_sec, cluster);
        if (fat16_is_eoc(next)) return 0;
        cluster = next;
    }
}

/* Like fat_find_entry_slot but matches files AND directories and additionally
 * reports the length of the LFN run immediately preceding the short entry (so a
 * caller can free those slots too). *short_di = the short entry's traversal index
 * (see fat_dir_slot_pos); *nlfn = count of 0x0F slots that belong to it. Returns 1
 * found, 0 absent, -3 bad chain, -4 block error. */
static int fat_find_entry_run(struct fat_fs *fs, uint32_t parent_cluster,
                              const char *name83, uint8_t out_ent[32],
                              uint32_t *short_di, uint32_t *nlfn)
{
    const struct fat_bpb_info *b = &fs->bpb;
    uint8_t packed[11];
    int have_packed = (fat_pack_83(name83, packed) == 0);
    struct fat_lfn_acc acc;
    fat_lfn_reset(&acc);
    uint32_t di = 0, run = 0;

#define FAT_FER_SCAN_SLOT()                                                        \
    do {                                                                           \
        const uint8_t *e = g_dir_sec + o;                                          \
        if (e[0] == FAT_DIRENT_END) return 0;                                      \
        if (fat_dirent_is_lfn(e)) { fat_lfn_feed(&acc, e); run++; di++; continue; }\
        if (e[0] == FAT_DIRENT_FREE) { fat_lfn_reset(&acc); run = 0; di++;         \
                                       continue; }                                 \
        char longname[FAT_LFN_MAX + 1];                                            \
        int is_long = fat_lfn_finish(&acc, e, longname, sizeof longname);          \
        if ((fat_dirent_is_regular_file(e) || fat_dirent_is_dir(e)) && e[0] != '.')\
        {                                                                          \
            int match = (is_long && fat_ci_streq(longname, name83)) ||             \
                        (have_packed && fat_dirent_name_eq(e, packed));            \
            if (match) { fat_copy(out_ent, e, FAT_DIRENT_SIZE);                    \
                         *short_di = di; *nlfn = run; return 1; }                  \
        }                                                                          \
        run = 0; di++;                                                             \
    } while (0)

    if (parent_cluster == 0u) {
        for (uint32_t s = 0; s < b->root_dir_sectors; s++) {
            if (block_read(fs->bd, b->root_dir_start_lba + s, 1, g_dir_sec) != 0) return -4;
            for (uint32_t o = 0; o < 512u; o += FAT_DIRENT_SIZE) FAT_FER_SCAN_SLOT();
        }
        return 0;
    }
    uint32_t cluster = parent_cluster, guard = 0;
    while (1) {
        if (!fat_cluster_in_range(b, cluster)) return -3;
        if (++guard > b->count_of_clusters + 2u) return -3;
        uint32_t lba = fat_cluster_to_lba(b, cluster);
        for (uint8_t sc = 0; sc < b->sectors_per_cluster; sc++) {
            if (block_read(fs->bd, lba + sc, 1, g_dir_sec) != 0) return -4;
            for (uint32_t o = 0; o < 512u; o += FAT_DIRENT_SIZE) FAT_FER_SCAN_SLOT();
        }
        if (block_read(fs->bd, fat16_entry_sector(b, cluster), 1, g_fat_sec) != 0) return -4;
        uint16_t next = fat16_entry_in_sector(b, g_fat_sec, cluster);
        if (fat16_is_eoc(next)) return 0;
        cluster = next;
    }
#undef FAT_FER_SCAN_SLOT
}

/* Is directory `dir_cluster` empty (only "." and "..")? Returns 1 empty, 0 has a
 * live entry, -4 block error. */
static int fat_dir_is_empty(struct fat_fs *fs, uint32_t dir_cluster)
{
    const struct fat_bpb_info *b = &fs->bpb;
    uint32_t cluster = dir_cluster, guard = 0;
    while (1) {
        if (!fat_cluster_in_range(b, cluster)) return -4;
        if (++guard > b->count_of_clusters + 2u) return -4;
        uint32_t lba = fat_cluster_to_lba(b, cluster);
        for (uint8_t sc = 0; sc < b->sectors_per_cluster; sc++) {
            if (block_read(fs->bd, lba + sc, 1, g_dir_sec) != 0) return -4;
            for (uint32_t o = 0; o < 512u; o += FAT_DIRENT_SIZE) {
                const uint8_t *e = g_dir_sec + o;
                if (e[0] == FAT_DIRENT_END) return 1;
                if (e[0] == FAT_DIRENT_FREE) continue;
                if (fat_dirent_is_lfn(e)) continue;
                if (e[0] == '.') continue;   /* "." / ".." */
                return 0;                    /* a real entry -> not empty */
            }
        }
        if (block_read(fs->bd, fat16_entry_sector(b, cluster), 1, g_fat_sec) != 0) return -4;
        uint16_t next = fat16_entry_in_sector(b, g_fat_sec, cluster);
        if (fat16_is_eoc(next)) return 1;
        cluster = next;
    }
}

static int fat_replace_at(struct fat_fs *fs, uint32_t parent_cluster,
                          const char *name83, const void *data, uint32_t size)
{
    const struct fat_bpb_info *b = &fs->bpb;
    int auth = fat_file_exists(fs, "SCRATCH.TAG");
    if (auth != 1) return auth == -4 ? -4 : -34;
    uint8_t ent[FAT_DIRENT_SIZE];
    uint32_t old_n = 0u, new_n = 0u;
    uint32_t slot_lba = 0u, slot_off = 0u;

    if (!data && size != 0u) {
        return -1;
    }
    /* Match by long name OR 8.3 alias; replace rewrites only the short entry's
     * cluster+size fields, so the name (and any LFN slots) are left untouched. */
    int fr = fat_find_entry_slot(fs, parent_cluster, name83, ent,
                                 &slot_lba, &slot_off);
    if (fr == -4 || fr == -3) return -4;
    if (fr == 0) {
        return -1;   /* not found in the target directory */
    }

    int rc = fat16_collect_chain(fs, fat_dirent_first_cluster(ent),
                                 g_old_chain, FAT_MAX_FILE_CLUSTERS, &old_n);
    if (rc != 0) {
        return rc;
    }
    uint32_t bpc = 512u * b->sectors_per_cluster;
    new_n = (size + bpc - 1u) / bpc;
    if (new_n > FAT_MAX_FILE_CLUSTERS) {
        return -33;
    }
    if (new_n != 0u) {
        rc = fat16_find_free_clusters(fs, g_new_chain, new_n);
        if (rc != 0) {
            return rc;
        }
    }

    struct fat_journal j;
    j.state = FAT_JOURNAL_REPLACE; j.phase = FAT_JOURNAL_PREPARED;
    j.slot_lba = slot_lba; j.slot_off = (uint16_t)slot_off;
    j.old_n = (uint16_t)old_n; j.new_n = (uint16_t)new_n;
    for (uint32_t i = 0; i < FAT_DIRENT_SIZE; i++) j.old_ent[i] = ent[i];
    for (uint32_t i = 0; i < FAT_MAX_FILE_CLUSTERS; i++) {
        j.old_chain[i] = (uint16_t)(i < old_n ? g_old_chain[i] : 0);
        j.new_chain[i] = (uint16_t)(i < new_n ? g_new_chain[i] : 0);
    }
    if (fat_journal_write(fs, &j) != 0) return -4;
    if (new_n != 0u) {
        rc = fat16_write_payload(fs, g_new_chain, new_n, data, size);
        if (rc != 0) {
            return rc;
        }
        rc = fat16_link_chain(fs, g_new_chain, new_n);
        if (rc != 0) {
            return rc;
        }
    }
    j.phase = FAT_JOURNAL_FAT;
    if (fat_journal_write(fs, &j) != 0) return -4;

    if (block_read(fs->bd, slot_lba, 1, g_dir_sec) != 0) {
        return -4;
    }
    fat_dirent_set_fields(g_dir_sec + slot_off, FAT_ATTR_ARCHIVE,
                          (uint16_t)(new_n ? g_new_chain[0] : 0u), size);
    if (block_write(fs->bd, slot_lba, 1, g_dir_sec) != 0) {
        return -4;
    }

    j.phase = FAT_JOURNAL_DIR;
    if (fat_journal_write(fs, &j) != 0) return -4;
    rc = fat16_release_chain(fs, g_old_chain, old_n);
    if (rc != 0) return rc;
    return fat_journal_clear(fs);
}

/* Root-directory replace (unchanged public contract): the parent==0 case of
 * fat_replace_at. */
int fat_replace_file(struct fat_fs *fs, const char *name83,
                     const void *data, uint32_t size)
{
    return fat_replace_at(fs, 0u, name83, data, size);
}

/*
 * Phase B: make a new subdirectory `name83` inside directory `parent_cluster`
 * (0 = root). A directory is just a one-cluster "file" carrying "." (itself) and
 * ".." (its parent) as its first two entries, with the DIRECTORY attribute on its
 * parent entry. It takes the SAME journalled commit order as a file create — one
 * data cluster (the "." / ".." body), then the FAT link, then the parent
 * directory entry LAST as the commit point — so an interrupted mkdir leaves at
 * worst one unreferenced cluster the recovery path frees, never a half-linked dir.
 *
 * Returns 0; -1 malformed name; -4 block I/O; -30 no free cluster; -31 name
 * exists; -32 parent directory full; -33 n/a; -34 not authorized (no SCRATCH.TAG).
 * A name that does not fit 8.3 is stored as a VFAT long name (LFN slots + a hidden
 * unique 8.3 alias), same as fat_create_at.
 */
static int fat_mkdir_at(struct fat_fs *fs, uint32_t parent_cluster,
                        const char *name83)
{
    const struct fat_bpb_info *b = &fs->bpb;
    g_data_cache_valid = 0;
    int auth = fat_file_exists(fs, "SCRATCH.TAG");
    if (auth != 1) return auth == -4 ? -4 : -34;

    uint8_t packed[11];
    uint32_t nlfn = 0;
    int is_lfn = (fat_pack_83(name83, packed) != 0);
    if (is_lfn) {
        uint32_t nlen = 0; while (name83[nlen]) nlen++;
        if (nlen == 0 || nlen > FAT_LFN_MAX) return -1;
        int ga = fat_gen_alias(fs, parent_cluster, name83, packed);
        if (ga != 0) return ga;            /* -4 I/O, -32 no unique alias */
        nlfn = (nlen + FAT_LFN_PER_SLOT - 1u) / FAT_LFN_PER_SLOT;
    }

    /* 1. Must not already exist in the parent (file or subdir). */
    if (is_lfn) {
        int fr = fat_dir_find(fs, parent_cluster, name83, 0);
        if (fr == -4 || fr == -3) return -4;
        if (fr == 1)              return -31;
    } else if (parent_cluster == 0u) {
        uint8_t ent[FAT_DIRENT_SIZE];
        int fr = fat_find_root_entry(fs, packed, ent);
        if (fr == -4) return -4;
        if (fr == 1)  return -31;
    } else {
        int fr = fat_dir_find(fs, parent_cluster, name83, 0);
        if (fr == -4 || fr == -3) return -4;
        if (fr == 1)              return -31;
    }

    /* 2. A contiguous run of (nlfn + 1) free slots in the parent (nlfn LFN slots +
     *    the short dir entry), growing a full subdirectory as needed, and one free
     *    cluster for the new dir body. */
    uint32_t start_di = 0;
    int fs_rc;
    for (uint32_t attempt = 0; ; attempt++) {
        fs_rc = fat_find_free_run(fs, parent_cluster, nlfn + 1u, &start_di);
        if (fs_rc == -4 || fs_rc == -3) return -4;
        if (fs_rc == 1) break;
        if (parent_cluster == 0u || attempt >= 3u) return -32;
        int gr = fat_dir_grow(fs, parent_cluster);
        if (gr != 0) return (gr == -30) ? -30 : -4;
    }
    uint32_t slot_lba = 0, slot_off = 0;
    {
        int pr = fat_dir_slot_pos(fs, parent_cluster, start_di + nlfn, &slot_lba, &slot_off);
        if (pr != 0) return -4;
    }
    if (block_read(fs->bd, slot_lba, 1, g_dir_sec) != 0) return -4;
    uint8_t old_slot[FAT_DIRENT_SIZE];
    for (uint32_t i = 0; i < FAT_DIRENT_SIZE; i++) old_slot[i] = g_dir_sec[slot_off + i];

    uint32_t dclus = 0;
    int rc = fat16_find_free_clusters(fs, &dclus, 1);
    if (rc != 0) return rc;   /* -30 ENOSPC or -4 */

    /* 3. Journal the create (one new cluster, the dir body). old_ent = the slot's
     *    prior bytes, so an abort restores it and frees this one cluster. */
    struct fat_journal j;
    j.state = FAT_JOURNAL_CREATE; j.phase = FAT_JOURNAL_PREPARED;
    j.slot_lba = slot_lba; j.slot_off = (uint16_t)slot_off;
    j.old_n = 0; j.new_n = 1;
    for (uint32_t i = 0; i < FAT_DIRENT_SIZE; i++) j.old_ent[i] = old_slot[i];
    for (uint32_t i = 0; i < FAT_MAX_FILE_CLUSTERS; i++) {
        j.old_chain[i] = 0;
        j.new_chain[i] = (uint16_t)(i == 0 ? dclus : 0);
    }
    if (fat_journal_write(fs, &j) != 0) return -4;

    /* 4a. Write the dir body: "." -> this cluster, ".." -> parent (0 for root, per
     *     the FAT convention that a subdir of the root records ".." first-cluster
     *     0). All remaining slots zero (END), so the dir has exactly 2 entries and
     *     fat_find_free_slot lands on slot 2 next time. Build the whole cluster in
     *     g_data_sec, sector by sector (only sector 0 carries the dot entries). */
    uint32_t lba = fat_cluster_to_lba(b, dclus);
    for (uint8_t sc = 0; sc < b->sectors_per_cluster; sc++) {
        volatile uint8_t *z = (volatile uint8_t *)g_data_sec;
        for (uint32_t i = 0; i < 512u; i++) z[i] = 0;
        if (sc == 0) {
            /* "."  (name = ".          ") -> dclus */
            uint8_t *dot = g_data_sec + 0;
            dot[0] = '.';
            for (int i = 1; i < 11; i++) dot[i] = ' ';
            fat_dirent_set_fields(dot, FAT_ATTR_DIRECTORY, (uint16_t)dclus, 0);
            /* ".." (name = "..         ") -> parent (0 if root) */
            uint8_t *dd = g_data_sec + FAT_DIRENT_SIZE;
            dd[0] = '.'; dd[1] = '.';
            for (int i = 2; i < 11; i++) dd[i] = ' ';
            fat_dirent_set_fields(dd, FAT_ATTR_DIRECTORY, (uint16_t)parent_cluster, 0);
        }
        if (block_write(fs->bd, lba + sc, 1, g_data_sec) != 0) return -4;
    }
    j.phase = FAT_JOURNAL_DATA;
    if (fat_journal_write(fs, &j) != 0) return -4;

    /* 4b. Link the single cluster as EOC in every FAT copy. */
    rc = fat16_write_fat_entry(fs, dclus, (uint16_t)FAT16_EOC_WRITE);
    if (rc != 0) return rc;
    j.phase = FAT_JOURNAL_FAT;
    if (fat_journal_write(fs, &j) != 0) return -4;

    /* 4c. LFN slots (if any) preceding the parent directory entry, then the entry
     *     LAST — the commit point. DIRECTORY attr, size 0. */
    if (nlfn > 0) {
        int lr = fat_write_lfn_slots(fs, parent_cluster, start_di, nlfn, name83,
                                     fat_lfn_checksum(packed));
        if (lr != 0) return (lr == -4) ? -4 : -3;
    }
    if (block_read(fs->bd, slot_lba, 1, g_dir_sec) != 0) return -4;
    uint8_t *e = g_dir_sec + slot_off;
    fat_copy(e, packed, 11);
    fat_dirent_set_fields(e, FAT_ATTR_DIRECTORY, (uint16_t)dclus, 0);
    if (block_write(fs->bd, slot_lba, 1, g_dir_sec) != 0) return -4;
    if (fat_journal_clear(fs) != 0) return -4;
    return 0;
}

/*
 * Permanent remove of file/dir `name` from directory `parent_cluster` (0=root).
 * Frees the data chain and marks the short + preceding LFN slots 0xE5. A directory
 * must be empty. Journalled: the short-entry free is the atomic commit; advancing
 * the journal to phase=DIR lets recovery finish the chain free after a crash — no
 * live entry ever references a freed cluster. Returns 0; -2 ENOENT; -4 I/O;
 * -34 no SCRATCH.TAG; -35 dir not empty.
 * Phase 4: the chain is freed by fat16_free_chain_walk (walk the FAT, no staging
 * array, no length bound), so a tens-of-MB file's permanent erase works — the old
 * FAT_MAX_FILE_CLUSTERS/-33 cap is gone. The journal records only first_cluster
 * (in dst_lba), so recovery re-walks from there; old_chain[] is unused here.
 */
static int fat_unlink_at(struct fat_fs *fs, uint32_t parent_cluster, const char *name)
{
    g_data_cache_valid = 0;
    int auth = fat_file_exists(fs, "SCRATCH.TAG");
    if (auth != 1) return auth == -4 ? -4 : -34;

    uint8_t ent[FAT_DIRENT_SIZE];
    uint32_t short_di = 0, nlfn = 0;
    int fr = fat_find_entry_run(fs, parent_cluster, name, ent, &short_di, &nlfn);
    if (fr == -4 || fr == -3) return -4;
    if (fr == 0) return -2;

    if (fat_dirent_is_dir(ent)) {
        uint16_t dclus = fat_dirent_first_cluster(ent);
        if (dclus != 0u) {
            int em = fat_dir_is_empty(fs, dclus);
            if (em == -4) return -4;
            if (em == 0)  return -35;   /* refuse a non-empty directory */
        }
    }

    uint16_t first = fat_dirent_first_cluster(ent);

    uint32_t slot_lba = 0, slot_off = 0;
    if (fat_dir_slot_pos(fs, parent_cluster, short_di, &slot_lba, &slot_off) != 0) return -4;

    struct fat_journal j;
    j.state = FAT_JOURNAL_UNLINK; j.phase = FAT_JOURNAL_PREPARED;
    j.slot_lba = slot_lba; j.slot_off = (uint16_t)slot_off;
    j.dst_lba = first;      /* first cluster of the chain to free (walk from here) */
    j.dst_off = 0;
    j.old_n = 0; j.new_n = 0;
    for (uint32_t i = 0; i < FAT_DIRENT_SIZE; i++) j.old_ent[i] = ent[i];
    for (uint32_t i = 0; i < FAT_MAX_FILE_CLUSTERS; i++) {
        j.old_chain[i] = 0;
        j.new_chain[i] = 0;
    }
    if (fat_journal_write(fs, &j) != 0) return -4;

    /* Commit: free the short slot, then advance to DIR so a crash rolls forward
     * into the chain free. LFN slots + chain freed after the commit. */
    if (fat_mark_slot_deleted(fs, slot_lba, slot_off) != 0) return -4;
    j.phase = FAT_JOURNAL_DIR;
    if (fat_journal_write(fs, &j) != 0) return -4;

    for (uint32_t i = 0; i < nlfn; i++) {
        uint32_t llba = 0, loff = 0;
        if (fat_dir_slot_pos(fs, parent_cluster, short_di - nlfn + i, &llba, &loff) == 0)
            (void)fat_mark_slot_deleted(fs, llba, loff);
    }
    if (fat16_free_chain_walk(fs, first) != 0) return -4;
    return fat_journal_clear(fs);
}

/*
 * Relink (rename / move-to-bin) src `src_name` in `src_parent` to `dst_name` in
 * `dst_parent`. NO data copy: the dst entry reuses src's first_cluster/size/attr,
 * so moving a large file is O(1). Journalled MOVE: write the dst entry (transient
 * duplicate), commit at phase=DIR, then free the src slots. Recovery rolls the dst
 * back pre-commit or frees the src slot post-commit. Returns 0; -1 bad dst name;
 * -2 src ENOENT; -4 I/O; -30 ENOSPC (dst dir grow); -31 dst exists; -32 dst dir
 * full; -34 no SCRATCH.TAG.
 * ponytail: a mid-move crash of a CROSS-parent directory move can leave the moved
 * dir's ".." transiently pointing at the wrong parent (never corrupting: the dir
 * is always reachable by path, and a later successful move fixes it). Same-dir
 * case-only rename ("a"->"A") is refused as -31 (exists) — not needed here.
 */
static int fat_move_at(struct fat_fs *fs, uint32_t src_parent, const char *src_name,
                       uint32_t dst_parent, const char *dst_name)
{
    g_data_cache_valid = 0;
    int auth = fat_file_exists(fs, "SCRATCH.TAG");
    if (auth != 1) return auth == -4 ? -4 : -34;

    /* 1. Locate src (file OR dir) and its preceding LFN run. */
    uint8_t src_ent[FAT_DIRENT_SIZE];
    uint32_t src_di = 0, src_nlfn = 0;
    int fr = fat_find_entry_run(fs, src_parent, src_name, src_ent, &src_di, &src_nlfn);
    if (fr == -4 || fr == -3) return -4;
    if (fr == 0) return -2;
    int      src_is_dir = fat_dirent_is_dir(src_ent);
    uint16_t first      = fat_dirent_first_cluster(src_ent);

    /* 2. Build the dst name (8.3 or alias+LFN); dst must not already exist. */
    uint8_t packed[11];
    uint32_t nlfn = 0;
    int is_lfn = (fat_pack_83(dst_name, packed) != 0);
    if (is_lfn) {
        uint32_t nlen = 0; while (dst_name[nlen]) nlen++;
        if (nlen == 0 || nlen > FAT_LFN_MAX) return -1;
    }
    {
        int dr = fat_dir_find(fs, dst_parent, dst_name, 0);
        if (dr == -4 || dr == -3) return -4;
        if (dr == 1) return -31;
    }
    if (is_lfn) {
        int ga = fat_gen_alias(fs, dst_parent, dst_name, packed);
        if (ga != 0) return ga;         /* -4 I/O, -32 no unique alias */
        uint32_t nlen = 0; while (dst_name[nlen]) nlen++;
        nlfn = (nlen + FAT_LFN_PER_SLOT - 1u) / FAT_LFN_PER_SLOT;
    }

    /* 3. Reserve (nlfn+1) consecutive free slots in dst_parent, growing a subdir. */
    uint32_t start_di = 0;
    for (uint32_t attempt = 0; ; attempt++) {
        int rr = fat_find_free_run(fs, dst_parent, nlfn + 1u, &start_di);
        if (rr == -4 || rr == -3) return -4;
        if (rr == 1) break;
        if (dst_parent == 0u || attempt >= 3u) return -32;
        int gr = fat_dir_grow(fs, dst_parent);
        if (gr != 0) return (gr == -30) ? -30 : -4;
    }
    uint32_t dst_lba = 0, dst_off = 0;
    if (fat_dir_slot_pos(fs, dst_parent, start_di + nlfn, &dst_lba, &dst_off) != 0) return -4;
    uint32_t src_lba = 0, src_off = 0;
    if (fat_dir_slot_pos(fs, src_parent, src_di, &src_lba, &src_off) != 0) return -4;

/* __FAT_MOVE_ANCHOR2__ */
    /* 4. Journal PREPARED: src short slot (freed on commit) + dst short slot
     *    (rolled back pre-commit). No chain recorded — the chain is never touched. */
    struct fat_journal j;
    j.state = FAT_JOURNAL_MOVE; j.phase = FAT_JOURNAL_PREPARED;
    j.slot_lba = src_lba; j.slot_off = (uint16_t)src_off;
    j.dst_lba  = dst_lba; j.dst_off  = (uint16_t)dst_off;
    j.old_n = 0; j.new_n = 0;
    for (uint32_t i = 0; i < FAT_DIRENT_SIZE; i++) j.old_ent[i] = src_ent[i];
    for (uint32_t i = 0; i < FAT_MAX_FILE_CLUSTERS; i++) j.old_chain[i] = j.new_chain[i] = 0;
    if (fat_journal_write(fs, &j) != 0) return -4;

    /* 5. Write dst LFN slots (if any) then the dst short entry: copy src wholesale
     *    (preserves attr/cluster/size/time) and overwrite only the 8.3/alias name. */
    if (nlfn > 0) {
        int lr = fat_write_lfn_slots(fs, dst_parent, start_di, nlfn, dst_name,
                                     fat_lfn_checksum(packed));
        if (lr != 0) return (lr == -4) ? -4 : -3;
    }
    if (block_read(fs->bd, dst_lba, 1, g_dir_sec) != 0) return -4;
    fat_copy(g_dir_sec + dst_off, src_ent, FAT_DIRENT_SIZE);
    fat_copy(g_dir_sec + dst_off, packed, 11);
    if (block_write(fs->bd, dst_lba, 1, g_dir_sec) != 0) return -4;

    /* 6. Commit: dst is now authoritative. */
    j.phase = FAT_JOURNAL_DIR;
    if (fat_journal_write(fs, &j) != 0) return -4;

    /* 7. Post-commit: repoint a cross-parent directory's ".." to the new parent,
     *    then free the src short + LFN slots. */
    if (src_is_dir && dst_parent != src_parent && first != 0u) {
        uint32_t dlba = fat_cluster_to_lba(&fs->bpb, first);
        if (block_read(fs->bd, dlba, 1, g_dir_sec) != 0) return -4;
        fat_dirent_set_fields(g_dir_sec + FAT_DIRENT_SIZE, FAT_ATTR_DIRECTORY,
                              (uint16_t)dst_parent, 0);   /* ".." slot */
        if (block_write(fs->bd, dlba, 1, g_dir_sec) != 0) return -4;
    }
    if (fat_mark_slot_deleted(fs, src_lba, src_off) != 0) return -4;
    for (uint32_t i = 0; i < src_nlfn; i++) {
        uint32_t llba = 0, loff = 0;
        if (fat_dir_slot_pos(fs, src_parent, src_di - src_nlfn + i, &llba, &loff) == 0)
            (void)fat_mark_slot_deleted(fs, llba, loff);
    }
    return fat_journal_clear(fs);
}

/*
 * Split `path_rem` (in-mount remainder, no leading '/', e.g. "DOCS/NOTES/A.TXT")
 * into the parent directory remainder and the leaf 8.3 name. Writes the parent
 * remainder into parent_buf (cap bytes, "" for a root-level leaf) and points
 * *leaf at the last component within `path_rem`. Returns 0, or -1 if the leaf is
 * empty / a component overflows / the parent does not fit parent_buf.
 */
static int fat_path_split(const char *path_rem, char *parent_buf, uint32_t cap,
                          const char **leaf)
{
    int last_slash = -1;
    int n = 0;
    for (; path_rem[n]; n++) {
        if (path_rem[n] == '/') last_slash = n;
    }
    if (n == 0) return -1;                 /* empty remainder names no leaf */
    if (path_rem[n - 1] == '/') return -1; /* trailing slash: no leaf */
    if (last_slash < 0) {
        parent_buf[0] = '\0';              /* leaf lives at the mount root */
        *leaf = path_rem;
        return 0;
    }
    if ((uint32_t)last_slash >= cap) return -1;
    for (int i = 0; i < last_slash; i++) parent_buf[i] = path_rem[i];
    parent_buf[last_slash] = '\0';
    *leaf = path_rem + last_slash + 1;
    return 0;
}

/* Resolve the parent directory of in-mount `path_rem` to its first cluster
 * (0 = root). Sets *leaf to the leaf 8.3 name. Returns 0, or a negative code:
 * -1 malformed / parent not found / not a directory, -3 bad chain, -4 I/O. */
static int fat_resolve_parent(struct fat_fs *fs, const char *path_rem,
                              uint32_t *parent_cluster, const char **leaf)
{
    char parent[64];
    if (fat_path_split(path_rem, parent, sizeof(parent), leaf) != 0) {
        return -1;
    }
    if (parent[0] == '\0') {
        *parent_cluster = 0u;   /* leaf sits directly under the mount root */
        return 0;
    }
    uint32_t pc = 0, psz = 0;
    int rc = fat_resolve(fs, parent, 1 /*want dir*/, &pc, &psz);
    if (rc != 0) return rc;     /* -1 not found/not a dir, -3, -4 */
    *parent_cluster = pc;
    return 0;
}

/* Public: create a file at an in-mount path (may name a subdirectory leaf, e.g.
 * "DOCS/NOTES/A.TXT"). Resolves the parent dir, then creates the leaf in it. */
int fat_create_file_path(struct fat_fs *fs, const char *path_rem,
                         const void *data, uint32_t size)
{
    uint32_t parent_cluster = 0;
    const char *leaf = 0;
    int rc = fat_resolve_parent(fs, path_rem, &parent_cluster, &leaf);
    if (rc != 0) return rc == -3 ? -4 : rc;   /* bad chain -> I/O to the caller */
    return fat_create_at(fs, parent_cluster, leaf, data, size);
}

/* Public: make a subdirectory at an in-mount path (e.g. "DOCS/NEWDIR"). */
int fat_mkdir_path(struct fat_fs *fs, const char *path_rem)
{
    uint32_t parent_cluster = 0;
    const char *leaf = 0;
    int rc = fat_resolve_parent(fs, path_rem, &parent_cluster, &leaf);
    if (rc != 0) return rc == -3 ? -4 : rc;
    return fat_mkdir_at(fs, parent_cluster, leaf);
}

/* Public: replace an existing regular file at an in-mount path (may live in a
 * subdirectory, e.g. "DOCS/README.TXT"). Resolves the parent dir, then replaces
 * the leaf in it via the dual-mode fat_replace_at. Same return codes as
 * fat_replace_file, plus -1 if the parent path does not resolve to a directory. */
int fat_replace_file_path(struct fat_fs *fs, const char *path_rem,
                          const void *data, uint32_t size)
{
    uint32_t parent_cluster = 0;
    const char *leaf = 0;
    int rc = fat_resolve_parent(fs, path_rem, &parent_cluster, &leaf);
    if (rc != 0) return rc == -3 ? -4 : rc;
    return fat_replace_at(fs, parent_cluster, leaf, data, size);
}

/* Public: permanently remove the file/dir at an in-mount path. Resolves the parent
 * dir then unlinks the leaf. Same return codes as fat_unlink_at, plus -1 if the
 * parent path does not resolve to a directory. */
int fat_unlink_path(struct fat_fs *fs, const char *path_rem)
{
    uint32_t parent_cluster = 0;
    const char *leaf = 0;
    int rc = fat_resolve_parent(fs, path_rem, &parent_cluster, &leaf);
    if (rc != 0) return rc == -3 ? -4 : rc;
    return fat_unlink_at(fs, parent_cluster, leaf);
}

/* Public: rename/move the file/dir at in-mount path `old_rem` to `new_rem`.
 * Resolves both parents then relinks (no data copy). Same return codes as
 * fat_move_at, plus -1 if either parent path does not resolve to a directory. */
int fat_rename_path(struct fat_fs *fs, const char *old_rem, const char *new_rem)
{
    uint32_t src_parent = 0, dst_parent = 0;
    const char *src_leaf = 0, *dst_leaf = 0;
    int rc = fat_resolve_parent(fs, old_rem, &src_parent, &src_leaf);
    if (rc != 0) return rc == -3 ? -4 : rc;
    rc = fat_resolve_parent(fs, new_rem, &dst_parent, &dst_leaf);
    if (rc != 0) return rc == -3 ? -4 : rc;
    return fat_move_at(fs, src_parent, src_leaf, dst_parent, dst_leaf);
}
