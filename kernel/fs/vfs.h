/*
 * kernel/fs/vfs.h — v0.5 G-E minimal virtual filesystem.
 *
 * A small open/read/write/close file API over a mount table, so v0.6's shell and
 * init have a real file interface instead of calling fat.c directly (rule 6:
 * everything above talks to the VFS, not to a specific filesystem). It is
 * DELIBERATELY minimal (rule 5) and maps HONESTLY onto the FAT16 mechanism as it
 * actually exists after G-E — nothing is faked (rule 1):
 *
 *   - READS stream. vfs_read advances a per-handle byte cursor over
 *     fat_read_file_at; repeated reads walk the file forward. This is real
 *     incremental reading.
 *   - WRITES stage then commit-on-close. The FAT layer is create-only and
 *     whole-file (fat_create_file; no overwrite/append/seek — see ADR-0016), so
 *     vfs_write buffers the bytes in a single RAM staging area and vfs_close
 *     commits the whole file at once via fat_create_file. The file genuinely does
 *     NOT exist on disk until close, and there is NO partial/streaming on-disk
 *     write — that is exactly create-only semantics, exposed through a familiar
 *     handle API, not a pretend byte-at-a-time writer.
 *
 * Split like every module here into pure host-tested logic and QEMU-proven
 * mechanism:
 *   - This header holds the HARDWARE-INDEPENDENT logic: path→(mount,name)
 *     resolution, 8.3/flag validation, and open-handle table allocation. All
 *     `static inline`, byte-loop string ops (nm-clean — no memcmp/memcpy), and
 *     exercised in tests/kernel/test_vfs.c with no disk.
 *   - vfs.c holds the mechanism: it drives fat_stat / fat_read_file_at /
 *     fat_create_file over a real block device. Proven only in QEMU
 *     (vfs_selftest + tests/integration/vfs_test.py).
 *
 * Scope (UNVERIFIED / later work, stated so it is not implied): a single "/"
 * mount is what is exercised; multi-mount longest-prefix resolution is structured
 * for but not proven. Root directory only (no subdirectories). Create-only writes
 * (no overwrite/append/seek/truncate/delete). Not re-entrant — one write handle at
 * a time (single shared staging buffer), and fat.c's static sector buffers are
 * shared; the boot self-test is the only caller and runs single-threaded in the
 * interrupts-masked window.
 */
#ifndef BUDDY_FS_VFS_H
#define BUDDY_FS_VFS_H

#include <stdint.h>
#include "fat.h"   /* struct fat_fs, fat_pack_83 (8.3 validation) — prototypes only */

/* ---- limits (rule 5: small, bounded, static) ---- */
#define VFS_MAX_MOUNTS     4u
#define VFS_MAX_OPEN       6u
#define VFS_NAME_MAX      13u   /* 8.3 name + NUL */
#define VFS_PREFIX_MAX     8u   /* mount prefix, e.g. "/" */

/*
 * Largest file the minimal VFS will stage for a write, in bytes. A write is
 * buffered whole and committed on close (create-only backend), so this bounds the
 * single static staging buffer. It is intentionally BELOW FAT's 64 KiB create
 * ceiling (FAT_MAX_FILE_CLUSTERS*512) — the minimal VFS serves the small files a
 * shell/init writes; streaming/extend for larger files is later work and returns
 * VFS_EFBIG here rather than pretending to handle it.
 */
#define VFS_MAX_FILE_BYTES 8192u

/* ---- open flags ---- */
#define VFS_O_RDONLY 0x01u
#define VFS_O_WRONLY 0x02u
#define VFS_O_CREAT  0x04u

/* ---- return codes (0 ok, negative error) ---- */
#define VFS_OK          0
#define VFS_EINVAL     -1   /* bad path, flags, or arguments                     */
#define VFS_ENOENT     -2   /* no such file (RDONLY open of a missing file)      */
#define VFS_EMFILE     -3   /* open-handle table full                            */
#define VFS_EIO        -4   /* underlying block/FAT I/O error                    */
#define VFS_EBADF      -5   /* not an open fd, or wrong mode for the operation   */
#define VFS_EBUSY      -6   /* a write is already in progress (one stage buffer) */
#define VFS_EFBIG      -7   /* staged write would exceed VFS_MAX_FILE_BYTES      */
#define VFS_EEXIST     -8   /* O_CREAT of a file that already exists (create-only)*/
#define VFS_ENOTSUP    -9   /* unsupported flag combination                      */
#define VFS_ENOMOUNT  -10   /* mount table full (vfs_mount_fs)                   */
#define VFS_ENOSPC    -11   /* no free clusters / root-dir full at commit        */

/* A mounted filesystem: `prefix` (e.g. "/") owns paths beginning with it. */
struct vfs_mount {
    int           used;
    char          prefix[VFS_PREFIX_MAX];
    struct fat_fs *fs;
};

/* An open file handle. For a read handle `offset` is the byte cursor and `size`
 * is the on-disk size at open time. For a write handle `writing` is 1, `size` is
 * the number of bytes staged so far, and `offset` is unused. */
struct vfs_file {
    int            used;
    int            writing;
    struct fat_fs *fs;
    char           name[VFS_NAME_MAX];   /* resolved in-mount 8.3 name */
    uint32_t       size;
    uint32_t       offset;
};

/* ======================================================================== *
 *  Pure logic (static inline, nm-clean) — host-tested in test_vfs.c.
 * ======================================================================== */

/* Byte-loop string equality (no libc memcmp/strcmp in the freestanding kernel). */
static inline int vfs_streq(const char *a, const char *b)
{
    int i = 0;
    for (;;) {
        char ca = a[i], cb = b[i];
        if (ca != cb) {
            return 0;
        }
        if (ca == '\0') {
            return 1;
        }
        i++;
    }
}

/* If `path` begins with `prefix`, return the prefix length; else -1. A shorter
 * path than the prefix diverges at the NUL and returns -1. */
static inline int vfs_prefix_len(const char *path, const char *prefix)
{
    int i = 0;
    for (;;) {
        char p = prefix[i];
        if (p == '\0') {
            return i;            /* prefix fully consumed -> match */
        }
        if (path[i] != p) {
            return -1;           /* diverged (or path ended first) */
        }
        i++;
    }
}

/* Does `s` contain a '/'? Used to reject subdirectory paths (root only). */
static inline int vfs_has_slash(const char *s)
{
    for (int i = 0; s[i]; i++) {
        if (s[i] == '/') {
            return 1;
        }
    }
    return 0;
}

/* Only two flag combinations are supported: read-only, or create+write-only.
 * Anything else (0, plain WRONLY without CREAT = overwrite, RDONLY|WRONLY, …) is
 * rejected rather than silently reinterpreted. Returns 1 if `flags` is valid. */
static inline int vfs_flags_ok(uint32_t flags)
{
    if (flags == VFS_O_RDONLY) {
        return 1;
    }
    if (flags == (VFS_O_WRONLY | VFS_O_CREAT)) {
        return 1;
    }
    return 0;
}

/*
 * Resolve `path` against `mounts[0..n)`: pick the longest matching mount prefix,
 * then validate the remainder as a flat 8.3 name (non-empty, no '/', packs 8.3).
 * On success returns the mount index and, if `out_name` is non-NULL, points it at
 * the in-mount name within `path`. Returns -1 on any failure (no mount matched,
 * empty/subdir/invalid name). Pure — no I/O; the caller owns the mount array.
 */
static inline int vfs_resolve(const struct vfs_mount *mounts, int n,
                              const char *path, const char **out_name)
{
    if (!path || path[0] == '\0') {
        return -1;
    }
    int best = -1, best_len = -1;
    const char *best_rem = 0;
    for (int i = 0; i < n; i++) {
        if (!mounts[i].used) {
            continue;
        }
        int pl = vfs_prefix_len(path, mounts[i].prefix);
        if (pl > best_len) {
            best_len = pl;
            best     = i;
            best_rem = path + pl;
        }
    }
    if (best < 0) {
        return -1;
    }
    const char *rem = best_rem;
    if (rem[0] == '\0') {
        return -1;              /* the mount root itself names no file */
    }
    if (vfs_has_slash(rem)) {
        return -1;              /* subdirectory path — out of scope */
    }
    uint8_t packed[11];
    if (fat_pack_83(rem, packed) != 0) {
        return -1;              /* remainder is not a valid 8.3 name */
    }
    if (out_name) {
        *out_name = rem;
    }
    return best;
}

/*
 * v0.8 Phase 7: resolve `path` to a DIRECTORY (a mount root), not a file.
 *
 * Deliberately a separate function rather than a flag on vfs_resolve(): that one
 * returns -1 for an empty remainder precisely because a mount root names no FILE,
 * which is the correct answer for open/read/write and the wrong one for listing.
 * Folding both meanings into one function would have made "" mean two things
 * depending on a caller-supplied mode, which is how a path bug becomes a security
 * bug in a filesystem layer.
 *
 * Longest-prefix match as usual, then the remainder must be EMPTY (the mount root
 * itself) or a lone "/" that the prefix did not already consume. Anything else is
 * either a file name or a subdirectory, and FAT16-root-only has no subdirectories,
 * so it is -1 — an honest error, not an empty listing.
 *
 * Returns the mount index, or -1. Pure — no I/O; the caller owns the mount array.
 */
static inline int vfs_resolve_dir(const struct vfs_mount *mounts, int n,
                                  const char *path)
{
    if (!path || path[0] == '\0') {
        return -1;
    }
    int best = -1, best_len = -1;
    const char *best_rem = 0;
    for (int i = 0; i < n; i++) {
        if (!mounts[i].used) {
            continue;
        }
        int pl = vfs_prefix_len(path, mounts[i].prefix);
        if (pl > best_len) {
            best_len = pl;
            best     = i;
            best_rem = path + pl;
        }
    }
    if (best < 0) {
        return -1;
    }
    /* "/" mounted at "/" leaves "", and "/." is NOT accepted: this filesystem has
     * no directory entries, so there is no "." to resolve and pretending otherwise
     * would invent structure that does not exist. */
    if (best_rem[0] == '\0') {
        return best;
    }
    if (best_rem[0] == '/' && best_rem[1] == '\0') {
        return best;            /* trailing slash on the mount root */
    }
    return -1;                  /* a file name, or a subdirectory we do not have */
}

/* First free slot in an open-handle table, or -1 if full. */
static inline int vfs_fd_alloc(const struct vfs_file *files, int n){
    for (int i = 0; i < n; i++) {
        if (!files[i].used) {
            return i;
        }
    }
    return -1;
}

/* ======================================================================== *
 *  Mechanism API — implemented in vfs.c, proven only in QEMU.
 * ======================================================================== */

/* Clear the mount and open-handle tables and release the write staging buffer.
 * Idempotent; called before (re)initialising the VFS (e.g. the boot self-test). */
void vfs_reset(void);

/* Mount `fs` under `prefix` (e.g. "/"). Returns 0, VFS_EINVAL for a bad/oversized
 * prefix, or VFS_ENOMOUNT if the mount table is full. */
int vfs_mount_fs(const char *prefix, struct fat_fs *fs);

/* Open `path` with `flags` (VFS_O_RDONLY, or VFS_O_WRONLY|VFS_O_CREAT). On success
 * returns 0 and writes the handle id to *out_fd. Errors: VFS_EINVAL (path/flags),
 * VFS_ENOTSUP (unsupported flag combo), VFS_ENOENT (RDONLY, missing), VFS_EEXIST
 * (O_CREAT, already exists), VFS_EBUSY (a write is already open), VFS_EMFILE
 * (handle table full), VFS_EIO. */
int vfs_open(const char *path, uint32_t flags, int *out_fd);

/* Read up to `len` bytes from read handle `fd` at its cursor into `buf`, advancing
 * the cursor. Sets *out_read to the count (0 at EOF — a valid short read). Errors:
 * VFS_EBADF (not an open read handle), VFS_EIO. */
int vfs_read(int fd, void *buf, uint32_t len, uint32_t *out_read);

/* Append `len` bytes from `buf` to write handle `fd`'s staging buffer. Sets
 * *out_written to `len` on success. Errors: VFS_EBADF (not an open write handle),
 * VFS_EFBIG (would exceed VFS_MAX_FILE_BYTES). Nothing reaches disk until close. */
int vfs_write(int fd, const void *buf, uint32_t len, uint32_t *out_written);

/* Close `fd`. For a write handle this COMMITS the staged bytes as a new file via
 * fat_create_file and releases the staging buffer; the commit result is returned
 * (0 ok; VFS_EEXIST/VFS_EFBIG/VFS_EIO mapped from the FAT code). For a read handle
 * it simply frees the slot and returns 0. The handle is freed either way. Errors:
 * VFS_EBADF (not an open handle). */
int vfs_close(int fd);

/* Seek read handle `fd` to `offset`. */
int vfs_seek(int fd, uint32_t offset);

/*
 * v0.8 Phase 7: enumerate the directory `path` (a mount root — see
 * vfs_resolve_dir), invoking `cb(ctx, name, size)` once per real file entry. Drives
 * the existing fat_list_root(); no new FAT parsing.
 *
 * Returns the number of entries reported (>= 0), VFS_EINVAL if `path` does not
 * resolve to a mounted directory or `cb` is NULL, or VFS_EIO if the underlying FAT
 * read failed. An unmounted or unreadable volume therefore yields a real ERROR, not
 * the empty listing that would let a caller conclude "the disk is empty".
 *
 * The callback runs with the VFS lock HELD, so it must not call back into the VFS.
 * The one caller (sys_dir_list) only appends to a caller-owned staging buffer.
 */
int vfs_list(const char *path,
             void (*cb)(void *ctx, const char *name, uint32_t size), void *ctx);

#endif /* BUDDY_FS_VFS_H */
