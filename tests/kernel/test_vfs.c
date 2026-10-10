/*
 * tests/kernel/test_vfs.c — v0.5 G-E minimal VFS pure-logic host tests.
 *
 * Two parts, both hardware-free (no kernel .c linked), mirroring the split in
 * kernel/fs/vfs.h + fat.h:
 *
 *   1. PURE VFS LOGIC: path resolution (mount longest-prefix + flat-8.3 remainder
 *      validation), open-flag validation, and open-handle-table allocation — the
 *      static-inline helpers in vfs.h, exercised directly with stack-built tables.
 *
 *   2. RANGED-READ ARITHMETIC: a host mirror read_file_at() of fat.c's
 *      fat_read_file_at() (the primitive vfs_read's cursor advances over), run
 *      over the SAME real mtools-authored image the Makefile builds for test_fat.
 *      It proves the skip-whole-clusters + in-cluster-offset math against the known
 *      BIG.DAT formula and against whole-file reads — non-vacuously (rule 3), on
 *      the host, before QEMU. The block-backed mechanism (fat.c) and the VFS
 *      open/read/write/close state machine are proven in QEMU (vfs_selftest +
 *      tests/integration/vfs_test.py); this catches offset-math bugs cheaply.
 */
#include "../../kernel/fs/vfs.h"   /* pulls in fat.h too */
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
#define BIG_LEN 10000
static uint8_t big_byte(int i) { return (uint8_t)((i * 31 + 7) & 0xFF); }

static uint8_t *g_img;
static uint8_t *sector(uint32_t lba) { return g_img + (size_t)lba * 512u; }

/*
 * Host mirror of fat_read_file_at() — same skip/in-cluster-offset logic, reading
 * sectors from the in-RAM image instead of a block device. Return codes match:
 * >=0 bytes read, -1 not found, -3 bad chain.
 */
static long read_file_at(const struct fat_bpb_info *b, const char *name,
                         uint32_t file_off, uint8_t *out, uint32_t cap)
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
                goto done;
            }
            if (fat_dirent_is_regular_file(e) && fat_dirent_name_eq(e, packed)) {
                ent = e;
                break;
            }
        }
    }
done:
    if (!ent) {
        return -1;
    }
    uint32_t size = fat_dirent_file_size(ent);
    if (file_off >= size) {
        return 0;
    }
    uint32_t want = size - file_off;
    if (want > cap) {
        want = cap;
    }
    uint32_t bpc     = 512u * b->sectors_per_cluster;
    uint32_t cluster = fat_dirent_first_cluster(ent);
    uint32_t skip    = file_off / bpc;
    uint32_t guard   = 0;
    for (uint32_t i = 0; i < skip; i++) {
        if (!fat_cluster_in_range(b, cluster)) {
            return -3;
        }
        if (++guard > b->count_of_clusters + 2u) {
            return -3;
        }
        const uint8_t *fsec = sector(fat16_entry_sector(b, cluster));
        uint16_t next = fat16_entry_in_sector(b, fsec, cluster);
        if (fat16_is_eoc(next)) {
            return -3;
        }
        cluster = next;
    }
    uint32_t in_clus_off = file_off % bpc;
    uint32_t got = 0;
    while (got < want) {
        if (!fat_cluster_in_range(b, cluster)) {
            return -3;
        }
        if (++guard > 2u * (b->count_of_clusters + 2u)) {
            return -3;
        }
        uint32_t lba     = fat_cluster_to_lba(b, cluster);
        uint8_t  sc      = (uint8_t)(in_clus_off / 512u);
        uint32_t sec_off = in_clus_off % 512u;
        for (; sc < b->sectors_per_cluster && got < want; sc++) {
            const uint8_t *data = sector(lba + sc);
            uint32_t avail = 512u - sec_off;
            uint32_t n     = want - got;
            if (n > avail) {
                n = avail;
            }
            memcpy(out + got, data + sec_off, n);
            got     += n;
            sec_off  = 0;
        }
        in_clus_off = 0;
        if (got >= want) {
            break;
        }
        const uint8_t *fsec = sector(fat16_entry_sector(b, cluster));
        uint16_t next = fat16_entry_in_sector(b, fsec, cluster);
        if (fat16_is_eoc(next)) {
            break;
        }
        cluster = next;
    }
    return (long)got;
}

/* ---- part 1: pure VFS logic (no image) ---- */
static void test_pure_logic(void)
{
    CHECK(vfs_path_bounded("/") == 1, "root path is bounded");
    CHECK(vfs_path_bounded("/HELLO.TXT") == 1, "short path is bounded");
    CHECK(vfs_path_bounded("relative") == 0, "relative path is rejected");
    CHECK(vfs_path_bounded("/a//b") == 0,
          "empty interior path components are rejected");
    CHECK(VFS_MAX_PATH == 512u && VFS_MAX_DEPTH == 8u &&
          VFS_COMPONENT_MAX == 256u,
          "hierarchical path limits are explicit and finite");
    CHECK(vfs_path_bounded("/index.html") == 1, "long extension is bounded");
    CHECK(vfs_path_bounded("/DOCS/package.json") == 1, "long subdir leaf is bounded");
    CHECK((VFS_CAP_DIR_TRAVERSE & VFS_CAP_LONG_NAMES) == 0,
          "hierarchy and long-name capabilities are independent");

    /* flag validation */
    CHECK(vfs_flags_ok(VFS_O_RDONLY) == 1, "RDONLY is a valid flag combo");
    CHECK(vfs_flags_ok(VFS_O_WRONLY | VFS_O_CREAT) == 1, "WRONLY|CREAT is valid");
    CHECK(vfs_flags_ok(VFS_O_WRONLY) == 0, "WRONLY without CREAT (overwrite) rejected");
    CHECK(vfs_flags_ok(0) == 0, "no flags rejected");
    CHECK(vfs_flags_ok(VFS_O_RDONLY | VFS_O_WRONLY) == 0, "RDONLY|WRONLY rejected");

    /* fd-table allocation */
    struct vfs_file files[VFS_MAX_OPEN];
    memset(files, 0, sizeof(files));
    CHECK(vfs_fd_alloc(files, (int)VFS_MAX_OPEN) == 0, "first free fd is slot 0");
    files[0].used = 1;
    files[1].used = 1;
    CHECK(vfs_fd_alloc(files, (int)VFS_MAX_OPEN) == 2, "next free fd skips used slots");
    for (uint32_t i = 0; i < VFS_MAX_OPEN; i++) {
        files[i].used = 1;
    }
    CHECK(vfs_fd_alloc(files, (int)VFS_MAX_OPEN) == -1, "full fd table returns -1");

    /* path resolution against a single "/" mount */
    struct vfs_mount m[VFS_MAX_MOUNTS];
    memset(m, 0, sizeof(m));
    m[0].used = 1;
    strcpy(m[0].prefix, "/");

    const char *name = NULL;
    CHECK(vfs_resolve(m, (int)VFS_MAX_MOUNTS, "/HELLO.TXT", &name) == 0 &&
          name && strcmp(name, "HELLO.TXT") == 0,
          "resolve /HELLO.TXT -> mount 0, name HELLO.TXT");
    name = NULL;
    CHECK(vfs_resolve(m, (int)VFS_MAX_MOUNTS, "/hello.txt", &name) == 0 &&
          name && strcmp(name, "hello.txt") == 0,
          "resolve lower-case name (8.3-packable) succeeds, name passed through");
    CHECK(vfs_resolve(m, (int)VFS_MAX_MOUNTS, "HELLO.TXT", NULL) == -1,
          "relative path (no leading /) rejected");
    CHECK(vfs_resolve(m, (int)VFS_MAX_MOUNTS, "/", NULL) == -1,
          "the mount root itself names no file");
    CHECK(vfs_resolve(m, (int)VFS_MAX_MOUNTS, "/sub/dir.txt", NULL) == -1,
          "subdirectory path rejected (root only)");
    CHECK(vfs_resolve(m, (int)VFS_MAX_MOUNTS, "/TOOLONGNAME.TXT", NULL) == -1,
          "base name > 8 chars rejected");
    CHECK(vfs_resolve(m, (int)VFS_MAX_MOUNTS, "/A.TOOLONG", NULL) == -1,
          "extension > 3 chars rejected");
    CHECK(vfs_resolve(m, (int)VFS_MAX_MOUNTS, "", NULL) == -1, "empty path rejected");
    CHECK(vfs_resolve(m, (int)VFS_MAX_MOUNTS, NULL, NULL) == -1, "NULL path rejected");

    /* an unused mount is skipped; longest matching prefix wins */
    struct vfs_mount m2[VFS_MAX_MOUNTS];
    memset(m2, 0, sizeof(m2));
    m2[0].used = 1; strcpy(m2[0].prefix, "/");
    m2[1].used = 1; strcpy(m2[1].prefix, "/a/");   /* a deeper mount */
    name = NULL;
    CHECK(vfs_resolve(m2, (int)VFS_MAX_MOUNTS, "/a/b.txt", &name) == 1 &&
          name && strcmp(name, "b.txt") == 0,
          "longest-prefix: /a/b.txt resolves under the /a/ mount, name b.txt");
    name = NULL;
    CHECK(vfs_resolve(m2, (int)VFS_MAX_MOUNTS, "/x.txt", &name) == 0 &&
          name && strcmp(name, "x.txt") == 0,
          "longest-prefix: /x.txt falls back to the / mount");
    m2[0].used = 0;   /* now no "/" mount, only "/a/" */
    CHECK(vfs_resolve(m2, (int)VFS_MAX_MOUNTS, "/x.txt", NULL) == -1,
          "path matching no used mount is rejected");

    /*
     * v0.8 Phase 7: vfs_resolve_dir — the directory half, which exists because
     * vfs_resolve() correctly REFUSES the mount root ("/" names no file) and that
     * is the one path a listing has to accept. Every "-1" below is what makes
     * SYS_DIR_LIST return a real error instead of an empty listing, so a caller can
     * never read "the directory is empty" out of "that is not a directory".
     */
    CHECK(vfs_resolve_dir(m, (int)VFS_MAX_MOUNTS, "/") == 0,
          "resolve_dir: the mount root IS a directory (mount 0)");
    CHECK(vfs_resolve_dir(m, (int)VFS_MAX_MOUNTS, "/HELLO.TXT") == -1,
          "resolve_dir: a file name is not a directory");
    CHECK(vfs_resolve_dir(m, (int)VFS_MAX_MOUNTS, "/sub/") == -1,
          "resolve_dir: a subdirectory does not exist on FAT16-root-only");
    CHECK(vfs_resolve_dir(m, (int)VFS_MAX_MOUNTS, "/.") == -1,
          "resolve_dir: no fabricated '.' entry — this filesystem has none");
    CHECK(vfs_resolve_dir(m, (int)VFS_MAX_MOUNTS, "") == -1,
          "resolve_dir: empty path rejected");
    CHECK(vfs_resolve_dir(m, (int)VFS_MAX_MOUNTS, NULL) == -1,
          "resolve_dir: NULL path rejected");

    struct vfs_mount m3[VFS_MAX_MOUNTS];
    memset(m3, 0, sizeof(m3));
    CHECK(vfs_resolve_dir(m3, (int)VFS_MAX_MOUNTS, "/") == -1,
          "resolve_dir: nothing mounted -> a real error, NOT an empty directory");

    m3[0].used = 1; strcpy(m3[0].prefix, "/");
    m3[1].used = 1; strcpy(m3[1].prefix, "/a/");
    CHECK(vfs_resolve_dir(m3, (int)VFS_MAX_MOUNTS, "/a/") == 1,
          "resolve_dir: longest-prefix picks the deeper mount for its own root");
    CHECK(vfs_resolve_dir(m3, (int)VFS_MAX_MOUNTS, "/a") == -1,
          "resolve_dir: /a without the slash is a FILE name under /, not a mount root");
}

/* ---- part 2: ranged-read arithmetic over the real image ---- */
static void test_ranged_read(const struct fat_bpb_info *b)
{
    static uint8_t buf[BIG_LEN + 16];

    /* whole file at offset 0 == the formula */
    long n = read_file_at(b, "BIG.DAT", 0, buf, sizeof(buf));
    int ok = (n == BIG_LEN);
    for (long i = 0; ok && i < n; i++) {
        if (buf[i] != big_byte((int)i)) { ok = 0; }
    }
    CHECK(ok, "read_file_at(BIG.DAT, off=0, whole) == formula");

    /* a small head read */
    n = read_file_at(b, "BIG.DAT", 0, buf, 100);
    ok = (n == 100);
    for (long i = 0; ok && i < n; i++) {
        if (buf[i] != big_byte((int)i)) { ok = 0; }
    }
    CHECK(ok, "read_file_at head (off=0, len=100)");

    /* aligned mid read on a cluster boundary */
    n = read_file_at(b, "BIG.DAT", 512, buf, 512);
    ok = (n == 512);
    for (long i = 0; ok && i < n; i++) {
        if (buf[i] != big_byte((int)(512 + i))) { ok = 0; }
    }
    CHECK(ok, "read_file_at aligned (off=512, len=512)");

    /* UNALIGNED read crossing cluster boundaries (off not a multiple of 512) */
    n = read_file_at(b, "BIG.DAT", 700, buf, 1000);
    ok = (n == 1000);
    for (long i = 0; ok && i < n; i++) {
        if (buf[i] != big_byte((int)(700 + i))) { ok = 0; }
    }
    CHECK(ok, "read_file_at unaligned crossing clusters (off=700, len=1000)");

    /* deep mid read */
    n = read_file_at(b, "BIG.DAT", 5000, buf, 3000);
    ok = (n == 3000);
    for (long i = 0; ok && i < n; i++) {
        if (buf[i] != big_byte((int)(5000 + i))) { ok = 0; }
    }
    CHECK(ok, "read_file_at deep (off=5000, len=3000)");

    /* clamped at EOF: ask for 100 but only 10 remain */
    n = read_file_at(b, "BIG.DAT", BIG_LEN - 10, buf, 100);
    ok = (n == 10);
    for (long i = 0; ok && i < n; i++) {
        if (buf[i] != big_byte((int)(BIG_LEN - 10 + i))) { ok = 0; }
    }
    CHECK(ok, "read_file_at clamps to EOF (off=len-10, len=100 -> 10 bytes)");

    /* at/after EOF -> 0 bytes, not an error */
    CHECK(read_file_at(b, "BIG.DAT", BIG_LEN, buf, 100) == 0,
          "read_file_at at EOF returns 0 bytes");
    CHECK(read_file_at(b, "BIG.DAT", BIG_LEN + 500, buf, 100) == 0,
          "read_file_at past EOF returns 0 bytes");

    /* the property vfs_read relies on: streaming in chunks == the whole file */
    static uint8_t acc[BIG_LEN];
    uint32_t off = 0;
    int chunk_ok = 1;
    while (off < BIG_LEN) {
        long got = read_file_at(b, "BIG.DAT", off, acc + off, 512);
        if (got <= 0) { chunk_ok = 0; break; }
        off += (uint32_t)got;
    }
    if (chunk_ok) {
        if (off != BIG_LEN) { chunk_ok = 0; }
        for (int i = 0; chunk_ok && i < BIG_LEN; i++) {
            if (acc[i] != big_byte(i)) { chunk_ok = 0; }
        }
    }
    CHECK(chunk_ok, "streaming BIG.DAT in 512-byte cursor steps reconstructs the whole file");

    /* not found */
    CHECK(read_file_at(b, "NOPE.XXX", 0, buf, 16) == -1,
          "read_file_at on a missing file returns -1");
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        printf("FAIL: usage: test_vfs <fat16-image>\n");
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

    struct fat_bpb_info b;
    CHECK(fat_parse_bpb(g_img, &b) == 0, "fat_parse_bpb accepts the fixture");
    CHECK(b.type == FAT_TYPE_FAT16, "fixture is FAT16");

    test_pure_logic();
    test_ranged_read(&b);

    free(g_img);
    if (tests_failed == 0) {
        printf("test_vfs: %d/%d checks passed\n", tests_run, tests_run);
        return 0;
    }
    printf("test_vfs: %d/%d checks FAILED\n", tests_failed, tests_run);
    return 1;
}
