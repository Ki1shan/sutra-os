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
 * VFS_EBUSY). Memory movement uses vfs_copy() — a byte-wise copy through VOLATILE
 * pointers, the same nm-clean discipline as fat_copy()/ipc_copy(): at -O2 GCC would
 * otherwise lower a length-counted copy to a memcpy the freestanding kernel does
 * not link.
 *
 * v0.8 SMP: that "not re-entrant" used to be guaranteed by there being exactly one
 * caller — the single-threaded boot self-test in the interrupts-masked window. It is
 * no longer: SYS_FILE_OPEN/READ/WRITE/CLOSE are ring-3 syscalls, and on N CPUs two
 * user processes reach these tables at the same time. Every entry point is therefore
 * serialised by ONE lock (see g_vfs_lock below).
 */

#include "vfs.h"
#include "../include/spinlock.h"
#include <stdint.h>

static struct vfs_mount g_mounts[VFS_MAX_MOUNTS];
static struct vfs_file  g_files[VFS_MAX_OPEN];

/* The single write staging buffer and the handle that currently owns it (-1 =
 * free). A write handle appends here; close commits it whole via fat_create_file.
 * One buffer => one writer at a time (rule 5). */
static uint8_t g_stage[VFS_MAX_FILE_BYTES];
static int     g_write_fd = -1;

/* Commit target for the CURRENT subdir write handle: the in-mount remainder path
 * (e.g. "DOCS/NOTES/A.TXT", no leading '/'). One writer at a time, so one buffer,
 * exactly like g_stage. Only read when g_files[g_write_fd].subdir is set. */
static char    g_write_path[VFS_MAX_PATH];

/* Streaming write state, for a file that outgrows the whole-file g_stage buffer.
 * The single-writer rule (g_write_fd) makes one cluster buffer enough, exactly like
 * g_stage. Only touched while the writer holds the write fd.
 *
 * A write starts in the proven whole-file path (accumulate in g_stage, commit at
 * close via fat_create_file). The FIRST write that would overflow g_stage transitions
 * the handle to streaming: begin a FAT stream, drain the staged bytes through it, then
 * feed every further write in bytes-per-cluster chunks. Close flushes the partial
 * cluster and commits (fat_stream_commit); any append failure aborts (fat_stream_abort,
 * clusters walk-freed) and fails the write. A CREATE streams straight to its target.
 * A large in-place REPLACE streams the NEW content to a reserved root temp first and
 * swaps it in at close (unlink old, relink temp), so the old file is never at risk. */
#define VFS_STREAM_CLUSTER_MAX 32768u   /* 64 sectors * 512 = the -c 64 (32 KB) max;
                                         * matches fat.c's per-cluster sector handling */
#define VFS_STREAM_TMP "~SWAPTMP.TMP"   /* reserved root temp for crash-safe big REPLACE */
static uint8_t  g_cbuf[VFS_STREAM_CLUSTER_MAX];
static uint32_t g_cbuf_len;      /* bytes buffered in g_cbuf (< g_stream_bpc)          */
static uint32_t g_stream_bpc;    /* this volume's bytes-per-cluster (512..32768)       */
static int      g_streaming;     /* the current write handle is in streaming mode      */
static int      g_stream_failed; /* an append failed mid-stream; close must not commit */
static int      g_stream_replace;/* streaming a REPLACE: swap temp->final at close     */
static char     g_stream_final[VFS_MAX_PATH]; /* the real target rem for that swap      */

/*
 * v0.8 SMP: ONE lock over the mount table, the handle table, the staging buffer,
 * AND the fat.c/ata.c call sites reached from here.
 *
 * The races it closes are all test-then-claim or read-modify-write on the statics
 * above, and each one is a real corruption rather than a theoretical one:
 *   - vfs_open(WRONLY): `if (g_write_fd >= 0) return EBUSY;` ... `g_write_fd = fd;`
 *     Two CPUs both pass the check and both get a write handle, and then both append
 *     into the SAME g_stage at their own h->size — two files' bytes interleaved in
 *     one buffer, and whichever closes second commits the mixture.
 *   - vfs_fd_alloc(): scans for `!used` and the caller sets `used = 1` afterwards, so
 *     two CPUs are handed the SAME fd and each overwrites the other's fs/name/size.
 *   - vfs_read(): `h->offset += got` and vfs_write(): `h->size += len` are
 *     load-modify-stores on shared handles.
 *
 * The lock is held ACROSS the fat_*() calls on purpose, not by oversight: fat.c
 * keeps its own static sector buffers and ata.c its own single drive, so the FAT
 * layer is exactly as shared as this one. Deadlock-free because every wait below it
 * is a bounded poll — ata.c takes no locks and waits on drive status, never on an
 * IRQ (its header says so, and IF=0 here would make an IRQ wait hang), so a holder
 * always makes progress to its unlock.
 *
 * ponytail: one coarse FS lock held across block I/O, so a second CPU's file syscall
 * waits out the first one's disk access. Fine for a boot-time-config workload of a
 * handful of small files; split into per-handle locks plus a separate fat/ata lock
 * once fat.c takes per-call sector buffers.
 *
 * Lock order: leaf. Nothing is taken while holding it (fat/ata take none), so it can
 * never participate in a cycle.
 */
static spinlock_t g_vfs_lock = SPINLOCK_INIT;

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

/* Copy a NUL-terminated in-mount remainder path into g_write_path. Bounded by
 * VFS_MAX_PATH (the path already passed vfs_path_bounded, which caps it). Volatile
 * + byte loop, same nm-clean discipline as vfs_name_copy. */
static void vfs_path_copy(char *dst, const char *src)
{
    volatile char *d = (volatile char *)dst;
    int i = 0;
    for (; i < (int)VFS_MAX_PATH - 1 && src[i]; i++) {
        d[i] = src[i];
    }
    d[i] = '\0';
}

/* True if `name` packs to the SAME on-disk 8.3 directory entry as `guard`.
 * Comparing the PACKED form — not the raw string — is what makes the write guard
 * below unbypassable: fat_create_file/fat_replace_file also pack the name before
 * touching disk, so any spelling that would land on a guarded file's entry
 * ("kernel.elf", "KERNEL.ELF", ...) packs identically here. vfs_resolve hands the
 * caller the raw path bytes (not the uppercased form), so the old case-sensitive
 * vfs_name_eq() let lowercase spellings slip straight past. `name` already passed
 * fat_pack_83 in vfs_resolve, so the pack here cannot fail for it. */
static int vfs_name_packs_as(const char *name, const char *guard)
{
    uint8_t a[11], b[11];
    if (fat_pack_83(name, a) != 0 || fat_pack_83(guard, b) != 0) {
        return 0;
    }
    for (int i = 0; i < 11; i++) {
        if (a[i] != b[i]) {
            return 0;
        }
    }
    return 1;
}

void vfs_reset(void)
{
    uint64_t lf = spin_lock_irqsave(&g_vfs_lock);
    for (uint32_t i = 0; i < VFS_MAX_MOUNTS; i++) {
        g_mounts[i].used = 0;
    }
    for (uint32_t i = 0; i < VFS_MAX_OPEN; i++) {
        g_files[i].used = 0;
    }
    g_write_fd = -1;
    g_streaming     = 0;
    g_stream_failed = 0;
    g_cbuf_len      = 0;
    g_stream_replace = 0;
    g_stream_final[0] = '\0';
    spin_unlock_irqrestore(&g_vfs_lock, lf);
}

/*
 * Each public entry point below is a thin lock wrapper around a *_locked() body that
 * holds the original logic verbatim. Wrappers rather than a lock/unlock pair around
 * every `return` because vfs_open() alone has eleven exits — one missed unlock there
 * would wedge every file syscall on every CPU forever, and a spinlock is not
 * recursive so it cannot be papered over. The bodies are static and only ever called
 * with the lock held.
 */
static int vfs_mount_fs_locked(const char *prefix, struct fat_fs *fs)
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

int vfs_mount_fs(const char *prefix, struct fat_fs *fs)
{
    uint64_t lf = spin_lock_irqsave(&g_vfs_lock);
    int r = vfs_mount_fs_locked(prefix, fs);
    spin_unlock_irqrestore(&g_vfs_lock, lf);
    return r;
}

static int vfs_open_locked(const char *path, uint32_t flags, int *out_fd)
{
    if (!path || !out_fd) {
        return VFS_EINVAL;
    }
    if (flags & ~(VFS_O_RDONLY | VFS_O_WRONLY | VFS_O_CREAT | VFS_O_REPLACE)) {
        return VFS_EINVAL;      /* unknown flag bits */
    }
    if (!vfs_flags_ok(flags)) {
        return VFS_ENOTSUP;     /* valid bits, unsupported combination */
    }

    int writing = (flags & VFS_O_WRONLY) != 0;

    if (writing) {
        /* Phase B: a CREATE or in-place REPLACE into an existing subdirectory
         * ("/DIR/LEAF.EXT"). Detect it before the flat resolver (vfs_resolve
         * refuses any '/') and route the commit through fat_create_file_path
         * (create) or fat_replace_file_path (replace) — both resolve the parent
         * dir and operate on the leaf, so a subdir file is written exactly like a
         * root file. The SCRATCH.TAG gate lives in the FAT layer and still applies.
         *
         * Fix 2 (LFN write): a ROOT leaf that is NOT a legal 8.3 name (a VFAT long
         * name like "package2.json") also takes this path-based commit — the flat
         * branch below can only handle 8.3. fat_create_at generates the hidden alias
         * + LFN slots. The KERNEL/INIT/AI_SVC write guard is NOT bypassed: those are
         * 8.3 names, so a long-name request resolves to its own distinct alias entry
         * and can never reach one of the three protected 8.3 slots.
         * ponytail: guard stays keyed to the three 8.3 names; long names are safe by
         * construction (distinct alias, uniqueness-bumped), so no extra guard needed. */
        if (vfs_path_bounded(path)) {
            const char *rem = 0;
            int mi = vfs_resolve_path(g_mounts, (int)VFS_MAX_MOUNTS, path, &rem);
            uint8_t vfs_pack83[11];
            int long_root_leaf = mi >= 0 && rem[0] != '\0' && !vfs_has_slash(rem) &&
                                 fat_pack_83(rem, vfs_pack83) != 0;
            if (mi >= 0 && rem[0] != '\0' && (vfs_has_slash(rem) || long_root_leaf)) {
                struct fat_fs *fs = g_mounts[mi].fs;
                int replacing = (flags & VFS_O_REPLACE) != 0;
                /* Does the leaf already exist as a regular file in its subdir? */
                uint32_t c = 0, s = 0;
                int st = fat_resolve(fs, rem, 0 /*want file*/, &c, &s);
                if (st == -4 || st == -3) { return VFS_EIO; }
                if (replacing) {
                    if (st != 0) { return VFS_ENOENT; }  /* replace needs it to exist */
                } else {
                    if (st == 0) { return VFS_EEXIST; }  /* create-only: must not exist */
                }
                if (g_write_fd >= 0) {
                    return VFS_EBUSY;   /* single staging buffer -> one writer */
                }
                int fd = vfs_fd_alloc(g_files, (int)VFS_MAX_OPEN);
                if (fd < 0) {
                    return VFS_EMFILE;
                }
                vfs_path_copy(g_write_path, rem);
                g_files[fd].fs        = fs;
                g_files[fd].name[0]   = '\0';   /* subdir commit uses g_write_path */
                g_files[fd].size      = 0;
                g_files[fd].offset    = 0;
                g_files[fd].writing   = 1;
                g_files[fd].replacing = replacing;
                g_files[fd].subdir    = 1;
                g_files[fd].used      = 1;
                g_write_fd            = fd;
                *out_fd = fd;
                return VFS_OK;
            }
        }
        /* Flat / root-only create or replace (the proven path). Resolve to a single
         * 8.3 name — vfs_resolve REFUSES any '/', so only a root leaf reaches here. */
        const char *name = 0;
        int mi = vfs_resolve(g_mounts, (int)VFS_MAX_MOUNTS, path, &name);
        if (mi < 0) {
            return VFS_EINVAL;      /* no mount / empty / subdir / not 8.3 */
        }
        struct fat_fs *fs = g_mounts[mi].fs;

        /* Hardcoded write guard (defense-in-depth): refuse any write that would
         * create or replace one of the critical boot/system files. This is not a
         * permission system — it is four fixed names checked in PACKED 8.3 form so
         * no case/spelling variant can reach the same on-disk entry (see
         * vfs_name_packs_as). AI_KEY.BIN is the approval-HMAC key: if ring-3 could
         * overwrite it, a compromised AI service could install its own key and
         * self-approve mutating tool calls — so it is write/delete/rename locked. */
        if (vfs_name_packs_as(name, "KERNEL.ELF") ||
            vfs_name_packs_as(name, "INIT.ELF") ||
            vfs_name_packs_as(name, "AI_SVC.ELF") ||
            vfs_name_packs_as(name, "AI_KEY.BIN")) {
            return VFS_EPERM;
        }

        if (g_write_fd >= 0) {
            return VFS_EBUSY;   /* single staging buffer -> one writer at a time */
        }
        int st = fat_stat(fs, name, 0, 0);
        int replacing = (flags & VFS_O_REPLACE) != 0;
        if (!replacing && st == 0) {
            return VFS_EEXIST;  /* create-only: refuse an existing name */
        }
        if (replacing && st != 0) {
            return st == -4 ? VFS_EIO : VFS_ENOENT;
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
        g_files[fd].replacing = replacing;
        g_files[fd].subdir  = 0;
        g_files[fd].used    = 1;
        g_write_fd          = fd;
        *out_fd = fd;
        return VFS_OK;
    }

    /* read-only. Resolve the FULL path (may descend subdirectories) to the leaf
     * file's first cluster + size — reads then stream from that cluster, so a file
     * living in /DOCS/NOTES/A.TXT is read exactly like a root file. Unlike the write
     * path above, this does NOT go through the flat vfs_resolve (which refuses any
     * '/'); it re-resolves the whole path via vfs_resolve_path + fat_resolve. */
    if (!vfs_path_bounded(path)) {
        return VFS_EINVAL;      /* malformed path (empty component, too long, …) */
    }
    const char *rem = 0;
    int rmi = vfs_resolve_path(g_mounts, (int)VFS_MAX_MOUNTS, path, &rem);
    if (rmi < 0) {
        return VFS_EINVAL;
    }
    struct fat_fs *fs = g_mounts[rmi].fs;
    uint32_t size = 0;
    uint32_t first_cluster = 0;
    int st = fat_resolve(fs, rem, 0 /*want file*/, &first_cluster, &size);
    if (st == -1) {
        return VFS_ENOENT;
    }
    if (st == -4) {
        return VFS_EIO;
    }
    if (st != 0) {
        return VFS_EIO;   /* -3 bad chain */
    }
    int fd = vfs_fd_alloc(g_files, (int)VFS_MAX_OPEN);
    if (fd < 0) {
        return VFS_EMFILE;
    }
    g_files[fd].fs      = fs;
    /* A read handle streams by first_cluster; its `name` field is only consumed by
     * the write-close commit (fat_create_file), never on the read path. Leave it
     * empty rather than storing a misleading flat name for a subdir leaf. */
    g_files[fd].name[0] = '\0';
    g_files[fd].first_cluster = first_cluster;
    g_files[fd].size    = size;
    g_files[fd].offset  = 0;
    g_files[fd].read_cache_offset = 0;
    g_files[fd].read_cache_cluster = first_cluster;
    g_files[fd].read_cache_valid = 1;
    g_files[fd].writing = 0;
    g_files[fd].replacing = 0;
    g_files[fd].subdir  = 0;
    g_files[fd].used    = 1;
    *out_fd = fd;
    return VFS_OK;
}

int vfs_open(const char *path, uint32_t flags, int *out_fd)
{
    uint64_t lf = spin_lock_irqsave(&g_vfs_lock);
    int r = vfs_open_locked(path, flags, out_fd);
    spin_unlock_irqrestore(&g_vfs_lock, lf);
    return r;
}

/* Is `fd` a live handle in the given mode? mode 0 = read handle, 1 = write.
 * Caller holds g_vfs_lock — this reads g_files[]. */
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

static int vfs_read_locked(int fd, void *buf, uint32_t len, uint32_t *out_read)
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
    /* Read by the leaf's first cluster (resolved at open), NOT by a root-name
     * lookup — that is what lets a file inside a subdirectory be read. */
    int rc = fat_read_chain_at_cached(h->fs, h->first_cluster, h->size, h->offset,
                                      buf, len, &got, &h->read_cache_offset,
                                      &h->read_cache_cluster,
                                      &h->read_cache_valid);
    if (rc != 0) {
        return VFS_EIO;         /* -1/-3/-4 all surface as I/O to the caller */
    }
    h->offset += got;
    *out_read  = got;
    return VFS_OK;
}

int vfs_read(int fd, void *buf, uint32_t len, uint32_t *out_read)
{
    uint64_t lf = spin_lock_irqsave(&g_vfs_lock);
    int r = vfs_read_locked(fd, buf, len, out_read);
    spin_unlock_irqrestore(&g_vfs_lock, lf);
    return r;
}

/* Append n bytes into the cluster buffer, flushing each full cluster to the open
 * FAT stream. Returns 0, or the fat_stream_append rc (<0) on the first failed flush. */
static int vfs_stream_feed(struct fat_fs *fs, const uint8_t *src, uint32_t n)
{
    uint32_t i = 0;
    while (i < n) {
        uint32_t room = g_stream_bpc - g_cbuf_len;
        uint32_t take = (n - i < room) ? (n - i) : room;
        vfs_copy(g_cbuf + g_cbuf_len, src + i, take);
        g_cbuf_len += take;
        i          += take;
        if (g_cbuf_len == g_stream_bpc) {
            int rc = fat_stream_append(fs, g_cbuf, g_cbuf_len);
            if (rc != 0) {
                return rc;
            }
            g_cbuf_len = 0;
        }
    }
    return 0;
}

/* Transition the current write handle from whole-file staging to streaming and drain
 * the bytes already staged in g_stage through it. A CREATE streams straight to its
 * target; a large in-place REPLACE streams to a reserved root temp (VFS_STREAM_TMP)
 * so the old file stays intact until close swaps the temp in. Returns VFS_OK, or a
 * VFS_E* code (the stream is left closed on failure). */
static int vfs_stream_start(struct vfs_file *h)
{
    g_stream_bpc = fat_stream_cluster_bytes(h->fs);
    if (g_stream_bpc == 0 || g_stream_bpc > VFS_STREAM_CLUSTER_MAX) {
        return VFS_EFBIG;   /* geometry we cannot buffer one cluster of */
    }
    int brc;
    if (h->replacing) {
        /* Remember the real target, then stream to the temp. The old file is not
         * touched here or during the whole stream — a failed/aborted big REPLACE
         * leaves the original completely intact (better than a create abort). */
        g_stream_replace = 1;
        vfs_path_copy(g_stream_final, h->subdir ? g_write_path : h->name);
        (void)fat_unlink_path(h->fs, VFS_STREAM_TMP); /* drop a stale temp from a prior crash */
        brc = fat_stream_begin(h->fs, VFS_STREAM_TMP);
    } else {
        g_stream_replace = 0;
        brc = h->subdir ? fat_stream_begin_path(h->fs, g_write_path)
                        : fat_stream_begin(h->fs, h->name);
    }
    if (brc != 0) {
        g_stream_replace = 0;
        switch (brc) {
        case -31: return VFS_EEXIST;
        case -30: return VFS_ENOSPC;
        case -32: return VFS_ENOSPC;
        case -34: return VFS_EPERM;    /* SCRATCH.TAG gate not satisfied */
        case -4:  return VFS_EIO;
        default:  return VFS_EINVAL;
        }
    }
    g_cbuf_len      = 0;
    g_streaming     = 1;
    g_stream_failed = 0;
    if (h->size > 0) {   /* drain the <= VFS_MAX_FILE_BYTES already staged for this file */
        int rc = vfs_stream_feed(h->fs, g_stage, h->size);
        if (rc != 0) {
            fat_stream_abort(h->fs);
            g_streaming = 0;
            g_stream_replace = 0;   /* temp freed, old file untouched */
            return VFS_EIO;
        }
    }
    return VFS_OK;
}

static int vfs_write_locked(int fd, const void *buf, uint32_t len, uint32_t *out_written)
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

    /* Already streaming: feed straight into the cluster buffer, no size ceiling. */
    if (g_streaming && g_write_fd == fd) {
        if (g_stream_failed) {
            return VFS_EIO;   /* a prior append aborted the stream; file is gone */
        }
        int rc = vfs_stream_feed(h->fs, (const uint8_t *)buf, len);
        if (rc != 0) {
            fat_stream_abort(h->fs);
            g_streaming     = 0;
            g_stream_failed = 1;   /* close will just release the slot */
            return VFS_EIO;
        }
        h->size     += len;
        *out_written = len;
        return VFS_OK;
    }

    /* Small path unchanged: accumulate the whole file in g_stage. */
    if (len <= VFS_MAX_FILE_BYTES - h->size) {
        vfs_copy(g_stage + h->size, buf, len);
        h->size     += len;
        *out_written = len;
        return VFS_OK;
    }

    /* This write would overflow g_stage -> switch to streaming. A CREATE streams to
     * its target; a large in-place REPLACE streams to a temp and swaps at close, so
     * either way there is no size ceiling and no data-loss window. */
    int src = vfs_stream_start(h);
    if (src != VFS_OK) {
        return src;
    }
    int rc = vfs_stream_feed(h->fs, (const uint8_t *)buf, len);
    if (rc != 0) {
        fat_stream_abort(h->fs);
        g_streaming     = 0;
        g_stream_failed = 1;
        return VFS_EIO;
    }
    h->size     += len;
    *out_written = len;
    return VFS_OK;
}

int vfs_write(int fd, const void *buf, uint32_t len, uint32_t *out_written)
{
    uint64_t lf = spin_lock_irqsave(&g_vfs_lock);
    int r = vfs_write_locked(fd, buf, len, out_written);
    spin_unlock_irqrestore(&g_vfs_lock, lf);
    return r;
}

static int vfs_close_locked(int fd)
{
    if (fd < 0 || fd >= (int)VFS_MAX_OPEN || !g_files[fd].used) {
        return VFS_EBADF;
    }
    struct vfs_file *h = &g_files[fd];

    if (!h->writing) {
        h->used = 0;            /* read handle: just release the slot */
        return VFS_OK;
    }

    /* Streaming write handle: flush the partial cluster and commit the dir entry. If a
     * prior append already aborted the stream (g_stream_failed), there is nothing to
     * commit — just release. Any commit/flush failure aborts (walk-frees the chain). */
    if (g_streaming && g_write_fd == fd) {
        int frc;
        if (g_stream_failed) {
            frc = -4;   /* stream already rolled back mid-write */
        } else if (g_cbuf_len > 0) {
            frc = fat_stream_append(h->fs, g_cbuf, g_cbuf_len);
            if (frc == 0) {
                frc = fat_stream_commit(h->fs);
            }
            if (frc != 0) {
                fat_stream_abort(h->fs);
            }
        } else {
            frc = fat_stream_commit(h->fs);
            if (frc != 0) {
                fat_stream_abort(h->fs);
            }
        }
        /* Big in-place REPLACE: the new content is now committed under VFS_STREAM_TMP
         * and the old file is still intact. Swap it in -- unlink old, then relink
         * temp->final (O(1) journalled MOVE). A crash before here leaves the old file
         * untouched; a crash between the unlink and the relink leaves the new data
         * under the temp name. No path ever loses data.
         * ponytail: worst case is a recoverable ~SWAPTMP.TMP, not a lost file. */
        if (frc == 0 && g_stream_replace) {
            int urc = fat_unlink_path(h->fs, g_stream_final);
            if (urc == 0) {
                frc = fat_rename_path(h->fs, VFS_STREAM_TMP, g_stream_final);
            } else {
                frc = urc;   /* old survives; temp holds the new data (orphan) */
            }
        }
        g_streaming      = 0;
        g_stream_failed  = 0;
        g_cbuf_len       = 0;
        g_stream_replace = 0;
        g_stream_final[0] = '\0';
        h->used         = 0;
        h->writing      = 0;
        if (g_write_fd == fd) {
            g_write_fd = -1;
        }
        switch (frc) {
        case 0:    return VFS_OK;
        case -30:  return VFS_ENOSPC;
        default:   return VFS_EIO;
        }
    }

    /* Write handle: COMMIT the staged bytes as a whole new file, then release the
     * handle and the staging buffer REGARDLESS of the result (a failed close must
     * not wedge the single write slot). A subdir handle commits via the path-aware
     * creator (parent resolved from g_write_path); root handles use the flat name. */
    int frc = h->subdir
            ? (h->replacing
                ? fat_replace_file_path(h->fs, g_write_path, g_stage, h->size)
                : fat_create_file_path(h->fs, g_write_path, g_stage, h->size))
            : (h->replacing
                ? fat_replace_file(h->fs, h->name, g_stage, h->size)
                : fat_create_file(h->fs, h->name, g_stage, h->size));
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

int vfs_close(int fd)
{
    uint64_t lf = spin_lock_irqsave(&g_vfs_lock);
    int r = vfs_close_locked(fd);
    spin_unlock_irqrestore(&g_vfs_lock, lf);
    return r;
}

int vfs_seek(int fd, uint32_t offset)
{
    uint64_t lf = spin_lock_irqsave(&g_vfs_lock);
    int r;
    if (fd < 0 || (unsigned int)fd >= VFS_MAX_OPEN || !g_files[fd].used) {
        r = VFS_EBADF;
    } else if (g_files[fd].writing) {
        r = VFS_ENOTSUP;
    } else {
        if (offset > g_files[fd].size) offset = g_files[fd].size;
        g_files[fd].offset = offset;
        r = VFS_OK;
    }
    spin_unlock_irqrestore(&g_vfs_lock, lf);
    return r;
}

static int vfs_list_locked(const char *path,
                           void (*cb)(void *ctx, const char *name, uint32_t size,
                                      int is_dir),
                           void *ctx)
{
    if (!path || !cb) {
        return VFS_EINVAL;
    }
    if (!vfs_path_bounded(path)) {
        return VFS_EINVAL;   /* malformed path (empty component, too long, …) */
    }
    /* Resolve the path to a DIRECTORY (the mount root, or any subdirectory). The
     * remainder after the mount prefix is walked by fat_resolve; "" is the root. */
    const char *rem = 0;
    int mi = vfs_resolve_path(g_mounts, (int)VFS_MAX_MOUNTS, path, &rem);
    if (mi < 0) {
        return VFS_ENOTSUP;
    }
    uint32_t dir_cluster = 0;
    int rr = fat_resolve(g_mounts[mi].fs, rem, 1 /*want dir*/, &dir_cluster, 0);
    if (rr == -1) {
        /* Path names a file, not a directory (or a component was missing). */
        return VFS_ENOTDIR;
    }
    if (rr != 0) {
        return VFS_EIO;   /* -3 bad chain / -4 block error */
    }
    /* fat_dir_list returns the entry count, or <0 if a directory sector could not
     * be read. Propagate the failure instead of reporting a short/empty listing:
     * "the disk is empty" and "the disk did not answer" must not look alike. */
    int n = fat_dir_list(g_mounts[mi].fs, dir_cluster, cb, ctx);
    if (n < 0) {
        return VFS_EIO;
    }
    return n;
}

int vfs_list(const char *path,
             void (*cb)(void *ctx, const char *name, uint32_t size, int is_dir),
             void *ctx)
{
    uint64_t lf = spin_lock_irqsave(&g_vfs_lock);
    int r = vfs_list_locked(path, cb, ctx);
    spin_unlock_irqrestore(&g_vfs_lock, lf);
    return r;
}

int vfs_statfs(uint64_t *out_total, uint64_t *out_free)
{
    if (!out_total || !out_free) return VFS_EINVAL;
    uint64_t lf = spin_lock_irqsave(&g_vfs_lock);
    int r = VFS_ENOTSUP;
    for (int i = 0; i < (int)VFS_MAX_MOUNTS; i++) {
        if (g_mounts[i].used) { r = fat_statfs(g_mounts[i].fs, out_total, out_free); break; }
    }
    spin_unlock_irqrestore(&g_vfs_lock, lf);
    return r;
}

static int vfs_get_capabilities_locked(const char *path,
                                       struct vfs_capabilities *out)
{
    if (!out || !path) {
        return VFS_EINVAL;
    }
    int mi = vfs_resolve_dir(g_mounts, (int)VFS_MAX_MOUNTS, path);
    if (mi < 0) {
        return VFS_ENOTSUP;
    }
    (void)mi;
    /* Advertise what the backend actually does after Phase A: streaming reads
     * (vfs_read) and directory listings (vfs_list) that DESCEND real subdirectory
     * chains (VFS_CAP_DIR_TRAVERSE), plus create-only writes that are still
     * ROOT-ONLY (VFS_CAP_FILE_CREATE — no subdir create until Phase B). Reads and
     * listings advertise traversal; the flat-root listing bit stays too since the
     * root is still a valid listing target. No long names (8.3), no permission
     * model (the write guard is three fixed names, not permissions), no ext4. */
    out->flags = VFS_CAP_FILE_READ | VFS_CAP_FILE_CREATE |
                 VFS_CAP_DIR_LIST_ROOT | VFS_CAP_DIR_TRAVERSE;
    /* 8.3 names, so the longest component is "NAME.EXT" = 12 chars (VFS_NAME_MAX-1).
     * Reads/listings now walk up to VFS_MAX_DEPTH nested components, so the deepest
     * path is the leading '/' + depth components each up to 12 chars + separators. */
    out->max_component = VFS_NAME_MAX - 1;                       /* 12 */
    out->max_path = VFS_MAX_PATH - 1;                            /* 63 (+NUL) */
    out->max_depth = VFS_MAX_DEPTH;                              /* 8 */
    return VFS_OK;
}

int vfs_get_capabilities(const char *path, struct vfs_capabilities *out)
{
    uint64_t lf = spin_lock_irqsave(&g_vfs_lock);
    int r = vfs_get_capabilities_locked(path, out);
    spin_unlock_irqrestore(&g_vfs_lock, lf);
    return r;
}

static int vfs_mkdir_locked(const char *path)
{
    if (!path) {
        return VFS_EINVAL;
    }
    if (!vfs_path_bounded(path)) {
        return VFS_EINVAL;   /* malformed (empty component, too long, bad 8.3) */
    }
    /* Resolve to the mount, then hand fat_mkdir_path the in-mount remainder — it
     * resolves the parent directory (may descend subdirs) and creates the leaf.
     * A bare mount root ("/") has an empty remainder and names no leaf: EINVAL. */
    const char *rem = 0;
    int mi = vfs_resolve_path(g_mounts, (int)VFS_MAX_MOUNTS, path, &rem);
    if (mi < 0 || rem[0] == '\0') {
        return VFS_EINVAL;
    }
    int rc = fat_mkdir_path(g_mounts[mi].fs, rem);
    switch (rc) {
    case 0:    return VFS_OK;
    case -31:  return VFS_EEXIST;   /* name already taken (file or dir)          */
    case -30:  return VFS_ENOSPC;   /* no free cluster for the dir body          */
    case -32:  return VFS_ENOSPC;   /* parent directory full (no-growth ceiling) */
    case -34:  return VFS_EPERM;    /* writes not authorized (no SCRATCH.TAG)    */
    case -1:   return VFS_EINVAL;   /* not 8.3 / parent missing / parent a file  */
    default:   return VFS_EIO;      /* -4 block error, or anything unexpected    */
    }
}

int vfs_mkdir(const char *path)
{
    uint64_t lf = spin_lock_irqsave(&g_vfs_lock);
    int r = vfs_mkdir_locked(path);
    spin_unlock_irqrestore(&g_vfs_lock, lf);
    return r;
}

/* Last path component of an in-mount remainder ("A/B/C.TXT" -> "C.TXT"). */
static const char *vfs_rem_leaf(const char *rem)
{
    const char *leaf = rem;
    for (const char *p = rem; *p; p++) {
        if (*p == '/') leaf = p + 1;
    }
    return leaf;
}

/* Same fixed write guard as vfs_open, applied to a path's leaf so a delete/rename
 * can never remove or shadow KERNEL/INIT/AI_SVC or the AI_KEY.BIN approval key (a
 * long-name leaf fails fat_pack_83 inside vfs_name_packs_as and is never a match). */
static int vfs_leaf_is_protected(const char *rem)
{
    const char *leaf = vfs_rem_leaf(rem);
    return vfs_name_packs_as(leaf, "KERNEL.ELF") ||
           vfs_name_packs_as(leaf, "INIT.ELF") ||
           vfs_name_packs_as(leaf, "AI_SVC.ELF") ||
           vfs_name_packs_as(leaf, "AI_KEY.BIN");
}

static int vfs_unlink_locked(const char *path)
{
    if (!path || !vfs_path_bounded(path)) {
        return VFS_EINVAL;
    }
    const char *rem = 0;
    int mi = vfs_resolve_path(g_mounts, (int)VFS_MAX_MOUNTS, path, &rem);
    if (mi < 0 || rem[0] == '\0') {
        return VFS_EINVAL;   /* no mount, or a bare mount root names no leaf */
    }
    if (vfs_leaf_is_protected(rem)) {
        return VFS_EPERM;
    }
    int rc = fat_unlink_path(g_mounts[mi].fs, rem);
    switch (rc) {
    case 0:    return VFS_OK;
    case -2:   return VFS_ENOENT;     /* no such leaf                            */
    case -35:  return VFS_ENOTEMPTY;  /* directory not empty                     */
    case -33:  return VFS_EFBIG;      /* chain longer than the bounded erase path*/
    case -34:  return VFS_EPERM;      /* writes not authorized (no SCRATCH.TAG)  */
    case -1:   return VFS_EINVAL;     /* parent not a dir / malformed            */
    default:   return VFS_EIO;
    }
}

int vfs_unlink(const char *path)
{
    uint64_t lf = spin_lock_irqsave(&g_vfs_lock);
    int r = vfs_unlink_locked(path);
    spin_unlock_irqrestore(&g_vfs_lock, lf);
    return r;
}

static int vfs_rename_locked(const char *old_path, const char *new_path)
{
    if (!old_path || !new_path) {
        return VFS_EINVAL;
    }
    if (!vfs_path_bounded(old_path) || !vfs_path_bounded(new_path)) {
        return VFS_EINVAL;
    }
    const char *orem = 0, *nrem = 0;
    int omi = vfs_resolve_path(g_mounts, (int)VFS_MAX_MOUNTS, old_path, &orem);
    int nmi = vfs_resolve_path(g_mounts, (int)VFS_MAX_MOUNTS, new_path, &nrem);
    if (omi < 0 || nmi < 0 || orem[0] == '\0' || nrem[0] == '\0') {
        return VFS_EINVAL;
    }
    if (omi != nmi) {
        return VFS_EINVAL;   /* cross-mount move is not supported (single "/" mount) */
    }
    if (vfs_leaf_is_protected(orem) || vfs_leaf_is_protected(nrem)) {
        return VFS_EPERM;
    }
    int rc = fat_rename_path(g_mounts[omi].fs, orem, nrem);
    switch (rc) {
    case 0:    return VFS_OK;
    case -2:   return VFS_ENOENT;   /* src not found                             */
    case -31:  return VFS_EEXIST;   /* dst name already taken                    */
    case -30:  return VFS_ENOSPC;   /* growing the dst directory hit ENOSPC      */
    case -32:  return VFS_ENOSPC;   /* dst directory full (no-growth ceiling)    */
    case -34:  return VFS_EPERM;    /* writes not authorized (no SCRATCH.TAG)    */
    case -1:   return VFS_EINVAL;   /* parent not a dir / malformed dst name     */
    default:   return VFS_EIO;
    }
}

int vfs_rename(const char *old_path, const char *new_path)
{
    uint64_t lf = spin_lock_irqsave(&g_vfs_lock);
    int r = vfs_rename_locked(old_path, new_path);
    spin_unlock_irqrestore(&g_vfs_lock, lf);
    return r;
}
