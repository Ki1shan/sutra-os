/*
 * kernel/fs/vfs.c — v0.5 G-E minimal VFS mechanism.
 *
 * The block-backed half of the minimal VFS: it drives the FAT16 mechanism
 * (fat_stat / fat_read_file_at / fat_create_file) behind a small open/read/write/
 * close handle API and a mount table. All hardware-independent logic (path
 * resolution, 8.3/flag validation, handle-table allocation) lives in vfs.h and is
 * host-tested (tests/kernel/test_vfs.c); this file adds only the stateful glue,
 * proven in QEMU by vfs_selftest + tests/integration/vfs_test.py.
 *
 * Honest mapping onto the create-only FAT layer (rule 1): reads STREAM (the
 * handle's byte cursor advances over fat_read_file_at); writes STAGE then
 * COMMIT-ON-CLOSE (bytes are buffered in one RAM staging area and written as a
 * whole new file by fat_create_file when the handle is closed — nothing touches
 * disk until then, matching FAT's whole-file create). No overwrite/append/seek is
 * claimed or faked; see vfs.h and ADR-0017 for the scope and its boundary.
 *
 * Lightweight + not re-entrant (rule 5): fixed-size tables and ONE shared staging
 * buffer, so at most one write handle exists at a time (a second write-open gets
 * VFS_EBUSY). fat.c's own static sector buffers are likewise shared; the only
 * caller is the single-threaded boot self-test in the interrupts-masked window.
 * Memory movement uses vfs_copy() — a byte-wise copy through VOLATILE pointers,
 * the same nm-clean discipline as fat_copy()/ipc_copy(): at -O2 GCC would
 * otherwise lower a length-counted copy to a memcpy the freestanding kernel does
 * not link.
 */

#include "vfs.h"
#include <stdint.h>

static struct vfs_mount g_mounts[VFS_MAX_MOUNTS];
static struct vfs_file  g_files[VFS_MAX_OPEN];

/* The single write staging buffer and the handle that currently owns it (-1 =
 * free). A write handle appends here; close commits it whole via fat_create_file.
 * One buffer => one writer at a time (rule 5). */
static uint8_t g_stage[VFS_MAX_FILE_BYTES];
static int     g_write_fd = -1;

/* Volatile byte copy — see file header (nm-clean; no lowered memcpy). */
static void vfs_copy(void *dst, const void *src, uint32_t len)
{
    volatile uint8_t       *d = (volatile uint8_t *)dst;
    const volatile uint8_t *s = (const volatile uint8_t *)src;
    for (uint32_t i = 0; i < len; i++) {
        d[i] = s[i];
    }
}

/* Copy a NUL-terminated in-mount name into a handle's fixed name buffer (already
 * validated as 8.3, so it fits VFS_NAME_MAX). Volatile + bounded (nm-clean). */
static void vfs_name_copy(char *dst, const char *src)
{
    volatile char *d = (volatile char *)dst;
    int i = 0;
    for (; i < (int)VFS_NAME_MAX - 1 && src[i]; i++) {
        d[i] = src[i];
    }
    d[i] = '\0';
}

void vfs_reset(void)
{
    for (uint32_t i = 0; i < VFS_MAX_MOUNTS; i++) {
        g_mounts[i].used = 0;
    }
    for (uint32_t i = 0; i < VFS_MAX_OPEN; i++) {
        g_files[i].used = 0;
    }
    g_write_fd = -1;
}

int vfs_mount_fs(const char *prefix, struct fat_fs *fs)
{
    if (!prefix || !fs || prefix[0] == '\0') {
        return VFS_EINVAL;
    }
    /* prefix must fit (with its NUL) in the fixed field */
    int plen = 0;
    while (prefix[plen]) {
        if (++plen >= (int)VFS_PREFIX_MAX) {
            return VFS_EINVAL;
        }
    }
    for (uint32_t i = 0; i < VFS_MAX_MOUNTS; i++) {
        if (!g_mounts[i].used) {
            volatile char *d = (volatile char *)g_mounts[i].prefix;
            int k = 0;
            for (; k < plen; k++) {
                d[k] = prefix[k];
            }
            d[k] = '\0';
            g_mounts[i].fs   = fs;
            g_mounts[i].used = 1;
            return VFS_OK;
        }
    }
    return VFS_ENOMOUNT;
}

int vfs_open(const char *path, uint32_t flags, int *out_fd)
{
    if (!path || !out_fd) {
        return VFS_EINVAL;
    }
    if (flags & ~(VFS_O_RDONLY | VFS_O_WRONLY | VFS_O_CREAT)) {
        return VFS_EINVAL;      /* unknown flag bits */
    }
    if (!vfs_flags_ok(flags)) {
        return VFS_ENOTSUP;     /* valid bits, unsupported combination */
    }

    const char *name = 0;
    int mi = vfs_resolve(g_mounts, (int)VFS_MAX_MOUNTS, path, &name);
    if (mi < 0) {
        return VFS_EINVAL;      /* no mount / empty / subdir / not 8.3 */
    }
    struct fat_fs *fs = g_mounts[mi].fs;
    int writing = (flags & VFS_O_WRONLY) != 0;

    if (writing) {
        if (g_write_fd >= 0) {
            return VFS_EBUSY;   /* single staging buffer -> one writer at a time */
        }
        int st = fat_stat(fs, name, 0, 0);
        if (st == 0) {
            return VFS_EEXIST;  /* create-only: refuse an existing name */
        }
        if (st == -4) {
            return VFS_EIO;
        }
        /* st == -1: not found -> good, this is a fresh create */
        int fd = vfs_fd_alloc(g_files, (int)VFS_MAX_OPEN);
        if (fd < 0) {
            return VFS_EMFILE;
        }
        g_files[fd].fs      = fs;
        vfs_name_copy(g_files[fd].name, name);
        g_files[fd].size    = 0;
        g_files[fd].offset  = 0;
        g_files[fd].writing = 1;
        g_files[fd].used    = 1;
        g_write_fd          = fd;
        *out_fd = fd;
        return VFS_OK;
    }

    /* read-only */
    uint32_t size = 0;
    int st = fat_stat(fs, name, &size, 0);
    if (st == -1) {
        return VFS_ENOENT;
    }
    if (st == -4) {
        return VFS_EIO;
    }
    int fd = vfs_fd_alloc(g_files, (int)VFS_MAX_OPEN);
    if (fd < 0) {
        return VFS_EMFILE;
    }
    g_files[fd].fs      = fs;
    vfs_name_copy(g_files[fd].name, name);
    g_files[fd].size    = size;
    g_files[fd].offset  = 0;
    g_files[fd].writing = 0;
    g_files[fd].used    = 1;
    *out_fd = fd;
    return VFS_OK;
}

/* Is `fd` a live handle in the given mode? mode 0 = read handle, 1 = write. */
static int vfs_fd_ok(int fd, int want_writing)
{
    if (fd < 0 || fd >= (int)VFS_MAX_OPEN) {
        return 0;
    }
    if (!g_files[fd].used) {
        return 0;
    }
    return g_files[fd].writing == want_writing;
}

int vfs_read(int fd, void *buf, uint32_t len, uint32_t *out_read)
{
    if (!buf || !out_read || !vfs_fd_ok(fd, 0)) {
        if (out_read) {
            *out_read = 0;
        }
        return VFS_EBADF;
    }
    *out_read = 0;
    if (len == 0) {
        return VFS_OK;
    }
    struct vfs_file *h = &g_files[fd];
    uint32_t got = 0;
    int rc = fat_read_file_at(h->fs, h->name, h->offset, buf, len, &got);
    if (rc != 0) {
        return VFS_EIO;         /* -1/-3/-4 all surface as I/O to the caller */
    }
    h->offset += got;
    *out_read  = got;
    return VFS_OK;
}

int vfs_write(int fd, const void *buf, uint32_t len, uint32_t *out_written)
{
    if (!buf || !out_written || !vfs_fd_ok(fd, 1)) {
        if (out_written) {
            *out_written = 0;
        }
        return VFS_EBADF;
    }
    *out_written = 0;
    if (len == 0) {
        return VFS_OK;
    }
    struct vfs_file *h = &g_files[fd];
    if (len > VFS_MAX_FILE_BYTES - h->size) {   /* overflow-safe ceiling check */
        return VFS_EFBIG;
    }
    vfs_copy(g_stage + h->size, buf, len);
    h->size     += len;
    *out_written = len;
    return VFS_OK;
}

int vfs_close(int fd)
{
    if (fd < 0 || fd >= (int)VFS_MAX_OPEN || !g_files[fd].used) {
        return VFS_EBADF;
    }
    struct vfs_file *h = &g_files[fd];

    if (!h->writing) {
        h->used = 0;            /* read handle: just release the slot */
        return VFS_OK;
    }

    /* Write handle: COMMIT the staged bytes as a whole new file, then release the
     * handle and the staging buffer REGARDLESS of the result (a failed close must
     * not wedge the single write slot). */
    int frc = fat_create_file(h->fs, h->name, g_stage, h->size);
    h->used    = 0;
    h->writing = 0;
    if (g_write_fd == fd) {
        g_write_fd = -1;
    }

    switch (frc) {
    case 0:    return VFS_OK;
    case -31:  return VFS_EEXIST;   /* raced to existence (single-threaded: n/a) */
    case -30:  return VFS_ENOSPC;   /* not enough free clusters                  */
    case -32:  return VFS_ENOSPC;   /* root directory full                       */
    case -33:  return VFS_EFBIG;    /* larger than the FAT create path supports  */
    case -1:   return VFS_EINVAL;   /* name not 8.3 (validated at open: n/a)     */
    default:   return VFS_EIO;      /* -4 block error, or anything unexpected    */
    }
}
