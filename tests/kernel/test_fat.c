/*
 * tests/kernel/test_fat.c — v0.5 G-D FAT16 pure-logic host tests.
 *
 * Parses a REAL FAT16 image (authored by mtools' mformat/mcopy — see
 * tests/integration/make_fat_image.py) using ONLY the pure parsers in
 * kernel/fs/fat.h, with no hardware and no kernel .c linked. The image is passed
 * as argv[1]; the Makefile generates it fresh before running this test. This is
 * deliberately non-vacuous (rule 3): the bytes under test were produced by the
 * canonical DOS-filesystem tool, and we assert our reader extracts exactly the
 * known content the generator wrote — including a 10000-byte file whose correct
 * reassembly proves FAT16 cluster-CHAIN following, not just a single read.
 *
 * The block-backed mechanism (fat.c pulling sectors through block_read) is NOT
 * tested here — it is proven only in QEMU by fat_selftest + fat_read_test.py.
 * Here the whole image sits in a host buffer and "read sector N" is buf+N*512.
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

/* ---- canonical test content (must match make_fat_image.py exactly) ---- */
static const char HELLO_TEXT[] = "Hello from Buddy OS G-D FAT16 reader!\n";
static const char MAGIC_DATA[] = "BUDDYFAT";
#define BIG_LEN 10000
static uint8_t big_byte(int i) { return (uint8_t)((i * 31 + 7) & 0xFF); }

static const uint8_t *g_img;   /* the whole image in memory */
static uint32_t       g_img_sectors;

static const uint8_t *sector(uint32_t lba) { return g_img + (size_t)lba * 512u; }

/*
 * Read a whole file by 8.3 name into `out` (cap bytes), following the FAT16
 * cluster chain with the pure helpers. Returns the byte count, or -1 on error.
 * This is the composition test: it drives fat_parse_bpb's layout, the root-dir
 * walk, fat_dirent_* accessors, fat_cluster_to_lba, fat16_entry_sector/
 * _in_sector, and fat16_is_eoc together over real bytes.
 */
static long read_file(const struct fat_bpb_info *b, const char *name,
                      uint8_t *out, uint32_t cap)
{
    uint8_t packed[11];
    if (fat_pack_83(name, packed) != 0) {
        return -1;
    }

    /* Walk the fixed-size root directory region for a matching regular file. */
    const uint8_t *ent = NULL;
    for (uint32_t s = 0; s < b->root_dir_sectors && !ent; s++) {
        const uint8_t *sec = sector(b->root_dir_start_lba + s);
        for (uint32_t o = 0; o < 512u; o += FAT_DIRENT_SIZE) {
            const uint8_t *e = sec + o;
            if (e[0] == FAT_DIRENT_END) {
                goto done_scan;   /* no entries past the end marker */
            }
            if (fat_dirent_is_regular_file(e) && fat_dirent_name_eq(e, packed)) {
                ent = e;
                break;
            }
        }
    }
done_scan:
    if (!ent) {
        return -1;
    }

    uint32_t size = fat_dirent_file_size(ent);
    if (size > cap) {
        return -2;   /* caller buffer too small */
    }

    uint32_t cluster = fat_dirent_first_cluster(ent);
    uint32_t copied = 0;
    uint32_t guard = 0;                         /* bound the walk against a cyclic FAT */
    const uint32_t bytes_per_cluster = 512u * b->sectors_per_cluster;

    while (copied < size) {
        if (!fat_cluster_in_range(b, cluster)) {
            return -3;                          /* chain left the valid data region */
        }
        if (++guard > b->count_of_clusters + 2u) {
            return -4;                          /* runaway / cyclic chain */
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
        (void)bytes_per_cluster;

        /* next cluster from the (single, non-straddling) FAT sector holding it */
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
        printf("FAIL: usage: test_fat <fat16-image>\n");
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
    g_img_sectors = (uint32_t)(sz / 512);

    /* ---- BPB parse + FAT type ---- */
    struct fat_bpb_info b;
    int rc = fat_parse_bpb(img, &b);
    CHECK(rc == 0, "fat_parse_bpb accepts the real mformat boot sector");
    CHECK(b.type == FAT_TYPE_FAT16, "image is detected as FAT16 (cluster-count algorithm)");
    CHECK(b.bytes_per_sector == 512, "bytes_per_sector parsed as 512");
    CHECK(b.num_fats >= 1, "num_fats parsed >= 1");
    CHECK(b.root_entry_count > 0, "root_entry_count parsed > 0");
    CHECK(b.fat_start_lba == b.reserved_sectors, "fat_start_lba == reserved_sectors");
    CHECK(b.root_dir_start_lba == b.reserved_sectors + (uint32_t)b.num_fats * b.fat_size_sectors,
          "root_dir_start_lba = reserved + num_fats*fat_size");
    CHECK(b.data_start_lba == b.root_dir_start_lba + b.root_dir_sectors,
          "data_start_lba = root_dir_start + root_dir_sectors");
    CHECK(b.data_start_lba < g_img_sectors, "data region starts within the image");
    CHECK(b.count_of_clusters >= 4085 && b.count_of_clusters < 65525,
          "cluster count is in the FAT16 band");

    /* ---- root directory: the three known files are present with right sizes ---- */
    {
        int saw_hello = 0, saw_magic = 0, saw_big = 0, regular = 0;
        for (uint32_t s = 0; s < b.root_dir_sectors; s++) {
            const uint8_t *sec = sector(b.root_dir_start_lba + s);
            for (uint32_t o = 0; o < 512u; o += FAT_DIRENT_SIZE) {
                const uint8_t *e = sec + o;
                if (e[0] == FAT_DIRENT_END) {
                    goto listed;
                }
                if (!fat_dirent_is_regular_file(e)) {
                    continue;
                }
                regular++;
                char nm[13];
                fat_dirent_format_name(e, nm);
                uint32_t fsz = fat_dirent_file_size(e);
                if (strcmp(nm, "HELLO.TXT") == 0) { saw_hello = 1; CHECK(fsz == sizeof(HELLO_TEXT) - 1, "HELLO.TXT size matches"); }
                if (strcmp(nm, "MAGIC.BIN") == 0) { saw_magic = 1; CHECK(fsz == sizeof(MAGIC_DATA) - 1, "MAGIC.BIN size matches"); }
                if (strcmp(nm, "BIG.DAT")   == 0) { saw_big   = 1; CHECK(fsz == BIG_LEN,              "BIG.DAT size matches"); }
            }
        }
    listed:
        CHECK(saw_hello, "root dir contains HELLO.TXT");
        CHECK(saw_magic, "root dir contains MAGIC.BIN");
        CHECK(saw_big,   "root dir contains BIG.DAT");
        CHECK(regular >= 3, "root dir has at least the three known regular files");
    }

    /* ---- read each file back byte-for-byte ---- */
    {
        uint8_t buf[64];
        long n = read_file(&b, "HELLO.TXT", buf, sizeof(buf));
        CHECK(n == (long)(sizeof(HELLO_TEXT) - 1), "HELLO.TXT read length matches");
        CHECK(n > 0 && memcmp(buf, HELLO_TEXT, (size_t)n) == 0, "HELLO.TXT content byte-for-byte");
    }
    {
        uint8_t buf[16];
        long n = read_file(&b, "MAGIC.BIN", buf, sizeof(buf));
        CHECK(n == (long)(sizeof(MAGIC_DATA) - 1), "MAGIC.BIN read length matches");
        CHECK(n == 8 && memcmp(buf, MAGIC_DATA, 8) == 0, "MAGIC.BIN content == 'BUDDYFAT'");
    }
    {
        /* The multi-cluster one: 10000 bytes / 512 = ~20 clusters, so a correct
         * read here proves the FAT16 chain was followed across cluster boundaries. */
        static uint8_t buf[BIG_LEN];
        long n = read_file(&b, "BIG.DAT", buf, sizeof(buf));
        CHECK(n == BIG_LEN, "BIG.DAT read length == 10000 (multi-cluster)");
        int mismatch = -1;
        if (n == BIG_LEN) {
            for (int i = 0; i < BIG_LEN; i++) {
                if (buf[i] != big_byte(i)) { mismatch = i; break; }
            }
        }
        CHECK(mismatch == -1, "BIG.DAT content byte-for-byte across the whole cluster chain");
        if (mismatch != -1) {
            printf("       (first BIG.DAT mismatch at byte %d)\n", mismatch);
        }
    }

    /* ---- case-insensitive 8.3 matching + name formatting ---- */
    {
        uint8_t packed[11];
        CHECK(fat_pack_83("hello.txt", packed) == 0, "fat_pack_83 accepts lowercase 8.3");
        CHECK(memcmp(packed, "HELLO   TXT", 11) == 0, "fat_pack_83 upper-cases + space-pads to 'HELLO   TXT'");
        CHECK(fat_pack_83("toolongname.txt", packed) == -1, "fat_pack_83 rejects base name > 8 chars");
        CHECK(fat_pack_83("a.четыре", packed) == -1 || fat_pack_83("file.name", packed) == -1,
              "fat_pack_83 rejects extension > 3 chars");
        uint8_t noext[11];
        CHECK(fat_pack_83("README", noext) == 0 && memcmp(noext, "README     ", 11) == 0,
              "fat_pack_83 packs an extension-less name");
    }
    {
        /* format round-trip for a synthetic entry */
        uint8_t e[32] = {0};
        memcpy(e, "README  MD ", 11);
        char nm[13];
        fat_dirent_format_name(e, nm);
        CHECK(strcmp(nm, "README.MD") == 0, "fat_dirent_format_name: 'README  MD ' -> 'README.MD'");
        memcpy(e, "NOEXT      ", 11);
        fat_dirent_format_name(e, nm);
        CHECK(strcmp(nm, "NOEXT") == 0, "fat_dirent_format_name: no extension -> no trailing dot");
    }

    free(img);
    if (tests_failed == 0) {
        printf("test_fat: %d/%d checks passed\n", tests_run, tests_run);
        return 0;
    }
    printf("test_fat: %d/%d checks FAILED\n", tests_failed, tests_run);
    return 1;
}
