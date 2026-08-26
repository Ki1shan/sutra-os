/*
 * kernel/fs/fat.c — v0.5 G-D FAT16 read-only mechanism.
 *
 * The block-backed half of the FAT16 reader: it pulls sectors through the block
 * layer (kernel/fs/block.h) and drives the pure parsers in fat.h over the real
 * on-disk bytes. All parsing/validation logic lives in fat.h and is host-tested
 * (tests/kernel/test_fat.c) against a real mtools-authored image; this file adds
 * only the I/O plumbing, proven in QEMU by fat_selftest() +
 * tests/integration/fat_read_test.py.
 *
 * Memory movement uses fat_copy() — a byte-wise copy through VOLATILE pointers,
 * the same discipline as ipc_copy() (channel.c) and uaccess.c: at -O2 GCC would
 * otherwise lower a variable-length copy loop to a memcpy() call, which this
 * freestanding kernel does not link. `nm` on the built kernel is checked to
 * carry no memcpy/memset reference.
 *
 * Lightweight (rule 5): only ONE sector is ever held at a time per purpose. A
 * FAT16 entry is 2 bytes and the sector size (512) is even, so a cluster's FAT
 * entry never straddles a sector boundary — the next-cluster lookup reads just
 * the single FAT sector containing it, never the whole 65 KiB FAT.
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
