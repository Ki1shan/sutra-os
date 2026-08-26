/*
 * tests/kernel/test_fat_write.c — v0.5 G-E FAT16 write pure-logic host tests.
 *
 * Companion to test_fat.c (which covers the read path). It exercises the pure
 * WRITE helpers in kernel/fs/fat.h — the LE writers, per-copy FAT-sector math,
 * FAT-entry store, and directory-entry field encode — and then composes them into
 * a full host `create_file()` over a REAL mtools-authored FAT16 image (the same
 * build/fat16_fixture.img the Makefile generates for test_fat). No hardware and
 * no kernel .c is linked; "read/write sector N" is just buf +/- N*512 in a host
 * copy of the image, exactly as test_fat.c does for reads.
 *
 * host `create_file()` mirrors fat.c's fat_create_file step-for-step (find a free
 * dir slot, scan for free clusters, write data, link every FAT copy, write the
 * dirent last) — the same relationship test_fat.c's read_file() has to
 * fat_read_file. It is deliberately non-vacuous (rule 3): after creating a file we
 * read it back with the independent read path and assert byte-for-byte content,
 * assert the PRE-EXISTING files are untouched, and assert BOTH FAT copies agree —
 * so a malformed chain or a clobbered neighbour is caught here on the host, before
 * QEMU. The privileged block-backed mechanism (fat.c + a real disk) and the
 * independent post-run mtools cross-check are proven in fat_write_test.py.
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

/* ---- canonical content (must match make_fat_image.py) ---- */
static const char HELLO_TEXT[] = "Hello from Buddy OS G-D FAT16 reader!\n";
#define BIG_LEN 10000
static uint8_t big_byte(int i)   { return (uint8_t)((i * 31 + 7) & 0xFF); }
#define WROTE_LEN 6000
static uint8_t wrote_byte(int i) { return (uint8_t)((i * 37 + 11) & 0xFF); }

static uint8_t *g_img;             /* mutable host copy of the whole image */
static uint32_t g_img_sectors;

static uint8_t *sector(uint32_t lba) { return g_img + (size_t)lba * 512u; }

/* ---- read path mirror (identical to test_fat.c's read_file) ---- */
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
                goto done_scan;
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
        return -2;
    }
    uint32_t cluster = fat_dirent_first_cluster(ent);
    uint32_t copied = 0, guard = 0;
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

/*
 * host create_file — mirror of fat.c's fat_create_file, using the pure helpers
 * over the in-memory image. Same return codes. `out_clusters`/`out_nclus` (when
 * non-NULL) report the allocated chain so the test can inspect it.
 */
static int create_file(const struct fat_bpb_info *b, const char *name83,
                       const uint8_t *data, uint32_t size,
                       uint32_t *out_clusters, uint32_t *out_nclus)
{
    uint8_t packed[11];
    if (fat_pack_83(name83, packed) != 0) {
        return -1;
    }

    /* 1. must not already exist */
    for (uint32_t s = 0; s < b->root_dir_sectors; s++) {
        const uint8_t *sec = sector(b->root_dir_start_lba + s);
        for (uint32_t o = 0; o < 512u; o += FAT_DIRENT_SIZE) {
            const uint8_t *e = sec + o;
            if (e[0] == FAT_DIRENT_END) {
                goto no_dup;
            }
            if (fat_dirent_is_regular_file(e) && fat_dirent_name_eq(e, packed)) {
                return -31;
            }
        }
    }
no_dup:;

    /* 2. find a free dir slot */
    uint32_t slot_lba = 0, slot_off = 0;
    int have_slot = 0;
    for (uint32_t s = 0; s < b->root_dir_sectors && !have_slot; s++) {
        uint8_t *sec = sector(b->root_dir_start_lba + s);
        for (uint32_t o = 0; o < 512u; o += FAT_DIRENT_SIZE) {
            if (fat_dirent_is_free_slot(sec + o)) {
                slot_lba = b->root_dir_start_lba + s;
                slot_off = o;
                have_slot = 1;
                break;
            }
        }
    }
    if (!have_slot) {
        return -32;
    }

    /* 3. reserve clusters */
    uint32_t bpc = 512u * b->sectors_per_cluster;
    uint32_t nclus = (size + bpc - 1u) / bpc;
    if (nclus > FAT_MAX_FILE_CLUSTERS) {
        return -33;
    }
    static uint32_t clus[FAT_MAX_FILE_CLUSTERS];
    if (nclus > 0) {
        uint32_t found = 0, last = b->count_of_clusters + 1u;
        for (uint32_t c = 2u; c <= last && found < nclus; c++) {
            const uint8_t *fsec = sector(fat16_entry_sector(b, c));
            if (fat16_entry_in_sector(b, fsec, c) == FAT16_FREE) {
                clus[found++] = c;
            }
        }
        if (found != nclus) {
            return -30;
        }
    }

    /* 4a. write data (zero-padded tail) */
    for (uint32_t k = 0; k < nclus; k++) {
        uint32_t lba = fat_cluster_to_lba(b, clus[k]);
        for (uint8_t sc = 0; sc < b->sectors_per_cluster; sc++) {
            uint8_t *dst = sector(lba + sc);
            memset(dst, 0, 512u);
            uint32_t off = k * bpc + (uint32_t)sc * 512u;
            if (off < size) {
                uint32_t n = size - off;
                if (n > 512u) {
                    n = 512u;
                }
                memcpy(dst, data + off, n);
            }
        }
    }

    /* 4b. link every FAT copy */
    for (uint32_t k = 0; k < nclus; k++) {
        uint16_t next = (k + 1u < nclus) ? (uint16_t)clus[k + 1u]
                                         : (uint16_t)FAT16_EOC_WRITE;
        for (uint8_t copy = 0; copy < b->num_fats; copy++) {
            uint8_t *fsec = sector(fat16_entry_sector_in_copy(b, copy, clus[k]));
            fat16_put_entry_in_sector(b, fsec, clus[k], next);
        }
    }

    /* 4c. write the directory entry last */
    uint8_t *e = sector(slot_lba) + slot_off;
    memcpy(e, packed, 11);
    fat_dirent_set_fields(e, FAT_ATTR_ARCHIVE, (uint16_t)(nclus ? clus[0] : 0u), size);

    if (out_clusters && out_nclus) {
        *out_nclus = nclus;
        for (uint32_t k = 0; k < nclus; k++) {
            out_clusters[k] = clus[k];
        }
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        printf("FAIL: usage: test_fat_write <fat16-image>\n");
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
    g_img = malloc((size_t)sz);
    if (!g_img || fread(g_img, 1, (size_t)sz, f) != (size_t)sz) {
        printf("FAIL: cannot read image\n");
        return 2;
    }
    fclose(f);
    g_img_sectors = (uint32_t)(sz / 512);

    struct fat_bpb_info b;
    CHECK(fat_parse_bpb(g_img, &b) == 0, "fat_parse_bpb accepts the fixture");
    CHECK(b.type == FAT_TYPE_FAT16, "fixture is FAT16");
    CHECK(b.num_fats >= 2, "fixture has >= 2 FAT copies (dual-FAT write is exercised)");

    /* ---- pure LE writers round-trip the readers ---- */
    {
        uint8_t buf[8] = {0};
        fat_wr16(buf, 0, 0xBEEF);
        CHECK(buf[0] == 0xEF && buf[1] == 0xBE, "fat_wr16 stores little-endian");
        CHECK(fat_rd16(buf, 0) == 0xBEEF, "fat_wr16/fat_rd16 round-trip");
        fat_wr32(buf, 0, 0xDEADBEEFu);
        CHECK(buf[0] == 0xEF && buf[1] == 0xBE && buf[2] == 0xAD && buf[3] == 0xDE,
              "fat_wr32 stores little-endian");
        CHECK(fat_rd32(buf, 0) == 0xDEADBEEFu, "fat_wr32/fat_rd32 round-trip");
    }

    /* ---- FAT entry store round-trips the reader; per-copy sector math ---- */
    {
        uint8_t fs_sec[512];
        memset(fs_sec, 0, sizeof(fs_sec));
        /* cluster 5's entry lives at byte 10 of its FAT sector */
        fat16_put_entry_in_sector(&b, fs_sec, 5, 0x1234);
        CHECK(fat16_entry_in_sector(&b, fs_sec, 5) == 0x1234,
              "fat16_put_entry_in_sector round-trips fat16_entry_in_sector");
        CHECK(fs_sec[10] == 0x34 && fs_sec[11] == 0x12, "entry stored little-endian at cluster*2");
        /* copy 0 sector == the read-path helper; copy 1 is one fat_size beyond */
        CHECK(fat16_entry_sector_in_copy(&b, 0, 5) == fat16_entry_sector(&b, 5),
              "fat16_entry_sector_in_copy(copy 0) == fat16_entry_sector");
        CHECK(fat16_entry_sector_in_copy(&b, 1, 5) ==
                  fat16_entry_sector(&b, 5) + b.fat_size_sectors,
              "FAT copy 1 sits fat_size_sectors after copy 0");
    }

    /* ---- directory-entry field encode round-trips the accessors ---- */
    {
        uint8_t e[32];
        memset(e, 0xAA, sizeof(e));
        uint8_t packed[11];
        fat_pack_83("NEWFILE.DAT", packed);
        memcpy(e, packed, 11);
        fat_dirent_set_fields(e, FAT_ATTR_ARCHIVE, 0x0007, 6000u);
        CHECK(fat_dirent_attr(e) == FAT_ATTR_ARCHIVE, "set_fields: attr read back");
        CHECK(fat_dirent_first_cluster(e) == 0x0007, "set_fields: first cluster read back");
        CHECK(fat_dirent_file_size(e) == 6000u, "set_fields: file size read back");
        CHECK(fat_rd16(e, 20) == 0, "set_fields: FstClusHI is 0 on FAT16");
        CHECK(e[12] == 0, "set_fields: NTRes cleared");
        CHECK(fat_dirent_is_regular_file(e), "created entry classifies as a regular file");
        char nm[13];
        fat_dirent_format_name(e, nm);
        CHECK(strcmp(nm, "NEWFILE.DAT") == 0, "created entry formats back to NEWFILE.DAT");
    }
    {
        uint8_t end = FAT_DIRENT_END, del = FAT_DIRENT_FREE, live = 'A';
        CHECK(fat_dirent_is_free_slot(&end),  "0x00 slot is free");
        CHECK(fat_dirent_is_free_slot(&del),  "0xE5 slot is free");
        CHECK(!fat_dirent_is_free_slot(&live), "an in-use slot is not free");
    }

    /* ---- full create over the real image, then read back independently ---- */
    {
        static uint8_t src[WROTE_LEN];
        for (int i = 0; i < WROTE_LEN; i++) {
            src[i] = wrote_byte(i);
        }
        uint32_t chain[FAT_MAX_FILE_CLUSTERS], nclus = 0;
        int rc = create_file(&b, "WROTE.DAT", src, WROTE_LEN, chain, &nclus);
        CHECK(rc == 0, "create_file(WROTE.DAT, 6000) succeeds");

        uint32_t bpc = 512u * b.sectors_per_cluster;
        CHECK(nclus == (WROTE_LEN + bpc - 1u) / bpc, "allocated exactly ceil(size/bpc) clusters");
        CHECK(nclus >= 2, "WROTE.DAT spans multiple clusters (chain, not a single cluster)");

        /* read it back with the independent read path */
        static uint8_t back[WROTE_LEN + 16];
        long n = read_file(&b, "WROTE.DAT", back, sizeof(back));
        CHECK(n == WROTE_LEN, "WROTE.DAT reads back at the written length");
        int mismatch = -1;
        if (n == WROTE_LEN) {
            for (int i = 0; i < WROTE_LEN; i++) {
                if (back[i] != wrote_byte(i)) { mismatch = i; break; }
            }
        }
        CHECK(mismatch == -1, "WROTE.DAT content byte-for-byte across the whole written chain");
        if (mismatch != -1) {
            printf("       (first WROTE.DAT mismatch at byte %d)\n", mismatch);
        }

        /* the chain: clusters strictly link k -> k+1, last is EOC, in BOTH copies */
        int chain_ok = 1, copies_agree = 1;
        for (uint32_t k = 0; k < nclus; k++) {
            const uint8_t *f0 = sector(fat16_entry_sector_in_copy(&b, 0, chain[k]));
            uint16_t v0 = fat16_entry_in_sector(&b, f0, chain[k]);
            for (uint8_t copy = 1; copy < b.num_fats; copy++) {
                const uint8_t *fc = sector(fat16_entry_sector_in_copy(&b, copy, chain[k]));
                if (fat16_entry_in_sector(&b, fc, chain[k]) != v0) {
                    copies_agree = 0;
                }
            }
            if (k + 1u < nclus) {
                if (v0 != (uint16_t)chain[k + 1u]) chain_ok = 0;
            } else {
                if (!fat16_is_eoc(v0)) chain_ok = 0;
            }
        }
        CHECK(chain_ok, "FAT chain links each cluster to the next, last is EOC");
        CHECK(copies_agree, "all FAT copies hold identical entries for the new chain");
    }

    /* ---- the pre-existing files must be untouched by the create ---- */
    {
        uint8_t buf[64];
        long n = read_file(&b, "HELLO.TXT", buf, sizeof(buf));
        CHECK(n == (long)(sizeof(HELLO_TEXT) - 1) &&
                  memcmp(buf, HELLO_TEXT, (size_t)n) == 0,
              "pre-existing HELLO.TXT still reads intact after the create");
    }
    {
        static uint8_t buf[BIG_LEN];
        long n = read_file(&b, "BIG.DAT", buf, sizeof(buf));
        int ok = (n == BIG_LEN);
        for (int i = 0; ok && i < BIG_LEN; i++) {
            if (buf[i] != big_byte(i)) { ok = 0; }
        }
        CHECK(ok, "pre-existing multi-cluster BIG.DAT still reads intact after the create");
    }

    /* ---- creating the same name again is refused ---- */
    {
        static uint8_t src[16];
        int rc = create_file(&b, "WROTE.DAT", src, 8, NULL, NULL);
        CHECK(rc == -31, "create_file refuses a duplicate name (-31)");
    }

    /* ---- an empty file: valid entry, first cluster 0, no clusters, reads 0 bytes ---- */
    {
        uint32_t nclus = 123;
        int rc = create_file(&b, "EMPTY.DAT", NULL, 0, NULL, &nclus);
        /* NULL data is safe because size 0 -> no data loop runs */
        CHECK(rc == 0, "create_file(EMPTY.DAT, 0) succeeds");
        uint8_t buf[4];
        long n = read_file(&b, "EMPTY.DAT", buf, sizeof(buf));
        CHECK(n == 0, "EMPTY.DAT reads back as 0 bytes");
    }

    free(g_img);
    if (tests_failed == 0) {
        printf("test_fat_write: %d/%d checks passed\n", tests_run, tests_run);
        return 0;
    }
    printf("test_fat_write: %d/%d checks FAILED\n", tests_failed, tests_run);
    return 1;
}
