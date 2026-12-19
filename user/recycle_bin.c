/*
 * user/recycle_bin.c — Recycle Bin policy. See recycle_bin.h for the contract.
 *
 * Freestanding ring-3 code: no libc, no kernel headers. Syscall numbers are the
 * stable ABI (kernel/arch/x86_64/cpu/syscall.h), duplicated as literals exactly
 * like user/ai_exec.c does. Real build only — never compiled under HOST_TEST, so
 * no int-0x80 seam is needed (the registry's host proof links stub handlers, not
 * this module). ponytail: add an #ifdef HOST_TEST extern sc() when a host test
 * first wants to exercise these directly.
 */
#include <stdint.h>
#include "recycle_bin.h"

#define SC_FILE_OPEN   12u
#define SC_FILE_READ   13u
#define SC_FILE_WRITE  14u
#define SC_FILE_CLOSE  15u
#define SC_DIR_LIST    20u
#define SC_MKDIR       46u
#define SC_UNLINK      49u
#define SC_RENAME      50u
#define O_RDONLY       0x01u
#define O_WRONLY       0x02u
#define O_CREAT        0x04u
#define O_REPLACE      0x08u

/* BUDDY errno values this module tests for by name. */
#define E_ENOENT       2
#define E_EFBIG        27     /* chain exceeds permanent-erase cap (FAT_MAX_FILE_CLUSTERS) */
#define E_EEXIST       17
#define E_ENOSPC       28
#define E_ENOTEMPTY    39
#define E_EINVAL       22

#define BIN_DIR        "/BIN"
#define BIN_INDEX      "/BIN/INDEX.TSV"
#define RB_INDEX_MAX   8192u   /* ponytail: index bounded to 8KB; deletes fail-closed past it */
#define RB_PATH_MAX    512u    /* == kernel SYSCALL_DIRPATH_MAX */
#define RB_MAX_ENTRIES 4096u   /* ponytail: linear bin-id probe, fine for a dev-OS bin */
#define RB_MAX_DEPTH   16       /* recursion bound for purging nested directories */
#define RB_LIST_BYTES  4096u

static inline int64_t sc(uint64_t n, uint64_t a, uint64_t b, uint64_t c)
{
    int64_t ret;
    __asm__ volatile("int $0x80" : "=a"(ret) : "a"(n), "D"(a), "S"(b), "d"(c) : "memory");
    return ret;
}

/* ---- freestanding string helpers ---- */

static uint32_t rb_len(const char *s) { uint32_t n = 0u; while (s[n]) n++; return n; }

/* out = dir + "/" + name, bounded by RB_PATH_MAX. Returns 0 on success, -1 if it
 * would overflow (the path is deeper/longer than the kernel accepts). */
static int rb_join(char *out, const char *dir, const char *name)
{
    uint32_t p = 0u, i;
    for (i = 0u; dir[i]; i++) { if (p >= RB_PATH_MAX - 1u) return -1; out[p++] = dir[i]; }
    if (p >= RB_PATH_MAX - 1u) return -1;
    out[p++] = '/';
    for (i = 0u; name[i]; i++) { if (p >= RB_PATH_MAX - 1u) return -1; out[p++] = name[i]; }
    out[p] = '\0';
    return 0;
}

/* Decimal of v into buf (max 10 digits + NUL). */
static void rb_utoa(uint32_t v, char *buf)
{
    char t[10]; int n = 0;
    if (v == 0u) { buf[0] = '0'; buf[1] = 0; return; }
    while (v > 0u && n < 10) { t[n++] = (char)('0' + (v % 10u)); v /= 10u; }
    int o = 0; while (n > 0) buf[o++] = t[--n];
    buf[o] = 0;
}

/* ---- INDEX.TSV whole-file read / replace-write ---- */

/* Ensure /BIN and an (at least empty) /BIN/INDEX.TSV exist. Idempotent. */
static int rb_ensure(void)
{
    int64_t rc = sc(SC_MKDIR, (uint64_t)(uintptr_t)BIN_DIR, 0, 0);
    if (rc < 0 && rc != -E_EEXIST) return (int)rc;
    /* Create the index only if absent (O_CREAT is create-only, so EEXIST = fine).
     * ABI note, learned the hard way in QEMU: SYS_FILE_OPEN returns the RAW VFS
     * codes (VFS_EEXIST == -8), while SYS_MKDIR/RENAME/UNLINK map their codes to
     * the Linux values (EEXIST == 17) — so "already exists" arrives as -8 here
     * but as -17 from the mutators. Accept both or every delete after the first
     * fails closed with the item renamed back. */
    int64_t fd = sc(SC_FILE_OPEN, (uint64_t)(uintptr_t)BIN_INDEX, O_CREAT | O_WRONLY, 0);
    if (fd >= 0) { (void)sc(SC_FILE_CLOSE, (uint64_t)fd, 0, 0); }
    else if (fd != -E_EEXIST && fd != -8) { return (int)fd; }
    return 0;
}

/* Read the whole index into buf (up to cap-1 bytes). Returns length, 0 if the
 * file is absent/empty, or a negative -errno on a real read error. */
static int rb_read_index(char *buf, uint32_t cap)
{
    int64_t fd = sc(SC_FILE_OPEN, (uint64_t)(uintptr_t)BIN_INDEX, O_RDONLY, 0);
    if (fd < 0) return (fd == -E_ENOENT) ? 0 : (int)fd;
    uint32_t off = 0u;
    while (off < cap - 1u) {
        int64_t got = sc(SC_FILE_READ, (uint64_t)fd,
                         (uint64_t)(uintptr_t)(buf + off), cap - 1u - off);
        if (got < 0) { (void)sc(SC_FILE_CLOSE, (uint64_t)fd, 0, 0); return (int)got; }
        if (got == 0) break;
        off += (uint32_t)got;
    }
    (void)sc(SC_FILE_CLOSE, (uint64_t)fd, 0, 0);
    buf[off] = 0;
    return (int)off;
}

/* Overwrite the index with `len` bytes. */
static int rb_write_index(const char *buf, uint32_t len)
{
    int64_t fd = sc(SC_FILE_OPEN, (uint64_t)(uintptr_t)BIN_INDEX, O_WRONLY | O_REPLACE, 0);
    if (fd == -E_ENOENT) {
        fd = sc(SC_FILE_OPEN, (uint64_t)(uintptr_t)BIN_INDEX, O_WRONLY | O_CREAT, 0);
    }
    if (fd < 0) return (int)fd;
    uint32_t off = 0u;
    while (off < len) {
        uint32_t n = len - off; if (n > 512u) n = 512u;
        int64_t w = sc(SC_FILE_WRITE, (uint64_t)fd,
                       (uint64_t)(uintptr_t)(buf + off), n);
        if (w < 0) { (void)sc(SC_FILE_CLOSE, (uint64_t)fd, 0, 0); return (int)w; }
        off += (uint32_t)w;
    }
    int64_t cl = sc(SC_FILE_CLOSE, (uint64_t)fd, 0, 0);
    return (cl < 0) ? (int)cl : 0;
}

/* PLACEHOLDER_RB_OPS */

int rb_delete(const char *path)
{
    if (!path || !path[0]) return -E_EINVAL;
    int e = rb_ensure();
    if (e) return e;

    /* Probe for a free bin id: rename fails with EEXIST if /BIN/<n> is taken. */
    char id[12]; char binpath[RB_PATH_MAX];
    int64_t rc = -E_EEXIST; uint32_t n = 0u;
    for (; n < RB_MAX_ENTRIES; n++) {
        rb_utoa(n, id);
        if (rb_join(binpath, BIN_DIR, id) != 0) return -E_EINVAL;
        rc = sc(SC_RENAME, (uint64_t)(uintptr_t)path, (uint64_t)(uintptr_t)binpath, 0);
        if (rc != -E_EEXIST) break;           /* success, or a real error */
    }
    if (rc < 0) return (int)rc;               /* incl. bin full: last EEXIST */

    /* Record "id\tpath\n". On any index failure, undo the move so the item is
     * never orphaned out of the index (fail-closed). */
    char idx[RB_INDEX_MAX];
    int ilen = rb_read_index(idx, sizeof idx);
    if (ilen < 0) { (void)sc(SC_RENAME, (uint64_t)(uintptr_t)binpath, (uint64_t)(uintptr_t)path, 0); return ilen; }
    uint32_t plen = rb_len(path), idn = rb_len(id);
    if ((uint32_t)ilen + idn + 1u + plen + 1u >= RB_INDEX_MAX) {
        (void)sc(SC_RENAME, (uint64_t)(uintptr_t)binpath, (uint64_t)(uintptr_t)path, 0);
        return -E_ENOSPC;
    }
    uint32_t p = (uint32_t)ilen, i;
    for (i = 0u; id[i]; i++)   idx[p++] = id[i];
    idx[p++] = '\t';
    for (i = 0u; path[i]; i++) idx[p++] = path[i];
    idx[p++] = '\n';
    e = rb_write_index(idx, p);
    if (e) { (void)sc(SC_RENAME, (uint64_t)(uintptr_t)binpath, (uint64_t)(uintptr_t)path, 0); return e; }
    return 0;
}

int rb_restore(const char *binid)
{
    if (!binid || !binid[0]) return -E_EINVAL;
    char idx[RB_INDEX_MAX];
    int ilen = rb_read_index(idx, sizeof idx);
    if (ilen < 0) return ilen;

    /* Find the line whose first field == binid; capture its original path. */
    char orig[RB_PATH_MAX]; int found = 0;
    uint32_t ls = 0u;
    while (ls < (uint32_t)ilen) {
        uint32_t le = ls; while (le < (uint32_t)ilen && idx[le] != '\n') le++;
        uint32_t tab = ls; while (tab < le && idx[tab] != '\t') tab++;
        uint32_t idn = tab - ls, k;
        int match = (idn == rb_len(binid));
        for (k = 0u; match && k < idn; k++) if (idx[ls + k] != binid[k]) match = 0;
        if (match && tab < le) {
            uint32_t on = 0u;
            for (k = tab + 1u; k < le && on < RB_PATH_MAX - 1u; k++) orig[on++] = idx[k];
            orig[on] = 0; found = 1; break;
        }
        ls = (le < (uint32_t)ilen) ? le + 1u : le;
    }
    if (!found) return -E_ENOENT;

    char binpath[RB_PATH_MAX];
    if (rb_join(binpath, BIN_DIR, binid) != 0) return -E_EINVAL;
    int64_t rc = sc(SC_RENAME, (uint64_t)(uintptr_t)binpath, (uint64_t)(uintptr_t)orig, 0);
    if (rc < 0) return (int)rc;

    /* Drop the restored line: copy every OTHER line into a fresh buffer. */
    char out[RB_INDEX_MAX]; uint32_t olen = 0u; ls = 0u;
    while (ls < (uint32_t)ilen) {
        uint32_t le = ls; while (le < (uint32_t)ilen && idx[le] != '\n') le++;
        uint32_t nx = (le < (uint32_t)ilen) ? le + 1u : le;
        uint32_t tab = ls; while (tab < le && idx[tab] != '\t') tab++;
        uint32_t idn = tab - ls, k; int match = (idn == rb_len(binid));
        for (k = 0u; match && k < idn; k++) if (idx[ls + k] != binid[k]) match = 0;
        if (!match) { for (k = ls; k < nx; k++) out[olen++] = idx[k]; }
        ls = nx;
    }
    return rb_write_index(out, olen);
}

/* PLACEHOLDER_RB_EMPTY */

/* Permanently remove `path` (file or directory tree). SC_UNLINK refuses a
 * non-empty dir with -ENOTEMPTY, so recurse into its children first, bounded
 * by RB_MAX_DEPTH. Propagates -EFBIG (chain past the erase cap) so rb_empty
 * keeps that item in the Bin. */
static int rb_purge_tree(const char *path, int depth)
{
    int64_t rc = sc(SC_UNLINK, (uint64_t)(uintptr_t)path, 0, 0);
    if (rc == 0 || rc == -E_ENOENT) return 0;
    if (rc != -E_ENOTEMPTY) return (int)rc;   /* incl. -EFBIG: un-freeable */
    if (depth >= RB_MAX_DEPTH) return -E_EINVAL;

    /* Non-empty dir: purge each child, then retry the dir itself. */
    char names[RB_LIST_BYTES];
    int64_t nb = sc(SC_DIR_LIST, (uint64_t)(uintptr_t)path,
                    (uint64_t)(uintptr_t)names, sizeof names);
    if (nb < 0) return (int)nb;
    uint32_t o = 0u; char child[RB_PATH_MAX];
    while (o < (uint32_t)nb) {
        const char *nm = names + o;
        while (o < (uint32_t)nb && names[o]) o++;   /* to end of this name */
        o++;                                        /* past the NUL */
        if (!nm[0]) continue;
        if (rb_join(child, path, nm) != 0) return -E_EINVAL;
        int e = rb_purge_tree(child, depth + 1);
        if (e) return e;
    }
    rc = sc(SC_UNLINK, (uint64_t)(uintptr_t)path, 0, 0);
    return (rc < 0) ? (int)rc : 0;
}

int rb_empty(void)
{
    char idx[RB_INDEX_MAX];
    int ilen = rb_read_index(idx, sizeof idx);
    if (ilen < 0) return ilen;

    /* Purge each item; keep only the lines whose purge failed. */
    char out[RB_INDEX_MAX]; uint32_t olen = 0u, ls = 0u; int first_err = 0;
    while (ls < (uint32_t)ilen) {
        uint32_t le = ls; while (le < (uint32_t)ilen && idx[le] != '\n') le++;
        uint32_t nx = (le < (uint32_t)ilen) ? le + 1u : le;
        uint32_t tab = ls; while (tab < le && idx[tab] != '\t') tab++;

        char id[12]; uint32_t idn = tab - ls, k;
        if (idn == 0u || idn >= sizeof id) { ls = nx; continue; }  /* skip junk */
        for (k = 0u; k < idn; k++) id[k] = idx[ls + k];
        id[idn] = 0;

        char binpath[RB_PATH_MAX];
        if (rb_join(binpath, BIN_DIR, id) != 0) { ls = nx; continue; }
        int e = rb_purge_tree(binpath, 0);
        if (e) {                                  /* un-freeable: keep the line */
            if (!first_err) first_err = e;
            for (k = ls; k < nx; k++) out[olen++] = idx[k];
        }
        ls = nx;
    }
    int w = rb_write_index(out, olen);
    return first_err ? first_err : w;
}

int rb_list(void (*cb)(void *ctx, const char *binid, const char *origpath), void *ctx)
{
    char idx[RB_INDEX_MAX];
    int ilen = rb_read_index(idx, sizeof idx);
    if (ilen < 0) return ilen;

    int count = 0; uint32_t ls = 0u;
    while (ls < (uint32_t)ilen) {
        uint32_t le = ls; while (le < (uint32_t)ilen && idx[le] != '\n') le++;
        uint32_t tab = ls; while (tab < le && idx[tab] != '\t') tab++;
        if (tab < le) {
            char id[12], orig[RB_PATH_MAX]; uint32_t k, on = 0u;
            uint32_t idn = tab - ls; if (idn >= sizeof id) idn = sizeof id - 1u;
            for (k = 0u; k < idn; k++) id[k] = idx[ls + k];
            id[idn] = 0;
            for (k = tab + 1u; k < le && on < RB_PATH_MAX - 1u; k++) orig[on++] = idx[k];
            orig[on] = 0;
            if (cb) cb(ctx, id, orig);
            count++;
        }
        ls = (le < (uint32_t)ilen) ? le + 1u : le;
    }
    return count;
}
