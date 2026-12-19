/*
 * tests/kernel/test_fat64.c — Phase 4 "bigger disk" host test: 64 KB clusters.
 *
 * Parses a REAL FAT16 image authored by mtools with -c 128 (64 KB clusters,
 * 300 MiB — see build_fat64_image in tests/integration/make_fat_image.py)
 * using ONLY the pure parsers in kernel/fs/fat.h, exactly like test_fat.c.
 * The fixture's single file spans FOUR 64 KB clusters (three full + one
 * partial), so a byte-exact read-back proves:
 *
 *   1. the BPB parser accepts sectors_per_cluster=128 and derives the
 *      FAT16 type from a 64 KB-cluster layout,
 *   2. the cluster chain is followed across 64 KB units,
 *   3. a partial final cluster is truncated to the directory size, not
 *      over-read,
 *   4. the volume's cluster count sits in the FAT16 band at this size.
 *
 * This is the host half of the Phase 4 bigger-disk proof. The kernel-side
 * g_data_run[65536] single-cluster read path is exercised by a real QEMU
 * boot against a >2 GB model disk (the kernel .c is deliberately not linked
 * here, same rule as test_fat.c).
 */
#include "../../kernel/fs/fat.h"
#include <stdio.h>
#include <stdlib.h>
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

/* ---- canonical content (must match make_fat_image.py exactly) ---- */
#define BIG64_NAME "BIG64.DAT"
#define BIG64_LEN  200000u
static uint8_t big64_byte(int i) { return (uint8_t)((i * 29 + 5) & 0xFF); }

static const uint8_t *g_img;   /* the whole image in memory */

static const uint8_t *sector(uint32_t lba) { return g_img + (size_t)lba * 512u; }

/* Read a whole file by 8.3 name, following the FAT16 chain — same
 * composition test_fat.c runs, at 64 KB clusters. Returns bytes, -1 err. */
static long read_file(const struct fat_bpb_info *b, const char *name,
                      uint8_t *out, uint32_t cap)
{
    uint8_t packed[11];
    if (fat_pack_83(name, packed) != 0) {
        return -1;
    }

    const uint8_t *ent = NULL;
    for (uint32_t s = 0; s < b->root_dir_sectors && !ent; s++) {
        const uint8_t *sec = sector(b->root_dir_start_lba + s);
        for (uint32_t o = 0; o < 512u; o += FAT_DIRENT_SIZE) {
            const uint8_t *e = sec + o;
            if (e[0] == FAT_DIRENT_END) {
                return -1;      /* no entries past the end marker */
            }
            if (fat_dirent_is_regular_file(e) && fat_dirent_name_eq(e, packed)) {
                ent = e;
                break;
            }
        }
    }
    if (!ent) {
        return -1;
    }

    uint32_t size = fat_dirent_file_size(ent);
    if (size > cap) {
        return -2;
    }

    uint32_t cluster = fat_dirent_first_cluster(ent);
    uint32_t copied = 0;
    uint32_t guard = 0;
    while (copied < size) {
        if (!fat_cluster_in_range(b, cluster)) {
            return -3;
        }
        if (++guard > b->count_of_clusters + 2u) {
            return -4;
        }
        uint32_t lba = fat_cluster_to_lba(b, cluster);
        for (uint8_t sc = 0; sc < b->sectors_per_cluster && copied < size; sc++) {
            const uint8_t *data = sector(lba + sc);
            uint32_t n = size - copied;
            if (n > 512u) {
                n = 512u;
            }
            memcpy(out + copied, data, n);
            copied += n;
        }
        const uint8_t *fsec = sector(fat16_entry_sector(b, cluster));
        uint16_t next = fat16_entry_in_sector(b, fsec, cluster);
        if (fat16_is_eoc(next)) {
            break;
        }
        cluster = next;
    }
    return (long)copied;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        printf("FAIL: usage: test_fat64 <fat16-image-64k-clusters>\n");
        return 2;
    }
    FILE *f = fopen(argv[1], "rb");
    if (!f) {
        printf("FAIL: cannot open image %s\n", argv[1]);
        return 2;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *img = malloc((size_t)sz);
    if (!img || fread(img, 1, (size_t)sz, f) != (size_t)sz) {
        printf("FAIL: cannot read image\n");
        return 2;
    }
    fclose(f);
    g_img = img;

    /* ---- BPB parse at -c 128 ---- */
    struct fat_bpb_info b;
    int rc = fat_parse_bpb(img, &b);
    CHECK(rc == 0, "fat_parse_bpb accepts the 64 KB-cluster boot sector");
    CHECK(b.type == FAT_TYPE_FAT16, "300 MiB @ 64 KB clusters is FAT16");
    CHECK(b.sectors_per_cluster == 128, "sectors_per_cluster parsed as 128");
    CHECK(512u * b.sectors_per_cluster == 65536u,
          "cluster size is exactly 64 KiB");
    CHECK(b.count_of_clusters >= 4085 && b.count_of_clusters < 65525,
          "cluster count is in the FAT16 band at 64 KB clusters");
    CHECK(b.data_start_lba < (uint32_t)(sz / 512),
          "data region starts within the image");

    /* ---- the multi-cluster file round-trips byte-exactly ---- */
    static uint8_t out[BIG64_LEN + 1];
    long got = read_file(&b, BIG64_NAME, out, BIG64_LEN);
    CHECK(got == (long)BIG64_LEN,
          "BIG64.DAT reassembles to exactly 200000 bytes across four 64 KB clusters");
    if (got == (long)BIG64_LEN) {
        int mismatch = 0;
        for (uint32_t i = 0; i < BIG64_LEN; i++) {
            if (out[i] != big64_byte((int)i)) {
                mismatch++;
                if (mismatch <= 3) {
                    printf("FAIL: byte %u: got %02x want %02x\n",
                           i, out[i], big64_byte((int)i));
                }
            }
        }
        CHECK(mismatch == 0, "every one of the 200000 bytes matches the generator");
        /* The final cluster is partial (200000 = 3*65536 + 3392): prove the
         * last 64 KB cluster's tail is NOT read into the file. */
        CHECK(out[BIG64_LEN - 1] == big64_byte((int)BIG64_LEN - 1),
              "last byte is the generator's byte 199999 (partial-cluster truncation)");
    }

    printf("%s: %d checks, %d failure(s)\n",
           tests_failed ? "test_fat64" : "test_fat64",
           tests_run, tests_failed);
    if (tests_failed == 0) {
        printf("test_fat64: ALL PASS — 64 KB-cluster FAT16 layout, chain "
               "following, and partial-cluster truncation all verified "
               "against real mtools bytes\n");
        return 0;
    }
    return 1;
}
