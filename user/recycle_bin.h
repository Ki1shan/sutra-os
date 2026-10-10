/*
 * user/recycle_bin.h — Recycle Bin policy, shared by the AI service (user/ai_exec.c,
 * gated behind operator approval) and INIT (user/init.c, manual/direct).
 *
 * The Bin is a REAL directory /BIN plus /BIN/INDEX.TSV, one line per item:
 *     <binid>\t<original absolute path>\n
 * Delete = SYS_RENAME(path -> /BIN/<binid>) + append the line (O(1) relink, no
 * data copy, so deleting a large file is cheap). Restore = the reverse rename +
 * drop the line. Empty = SYS_UNLINK every /BIN item (recursing into directories)
 * + rewrite the index to only the items that could NOT be freed.
 *
 * This module holds NO authority of its own: every mutation is a syscall the
 * caller already holds CAP_FS_WRITE for. It only adds the index bookkeeping.
 *
 * All functions return 0 on success or a negative kernel -errno (the BUDDY errno
 * ABI: 2=ENOENT, 17=EEXIST, 27=EFBIG, 28=ENOSPC, 39=ENOTEMPTY, 1=EPERM, 5=EIO,
 * 22=EINVAL). The caller maps that to whatever its layer reports.
 */
#ifndef RECYCLE_BIN_H
#define RECYCLE_BIN_H

/* Move `path` (a file or a directory) into the Bin, recording where it came from
 * so rb_restore can put it back. Fails closed: if the index cannot be updated the
 * move is rolled back so an item is never orphaned out of the index. */
int rb_delete(const char *path);

/* Move Bin item `binid` back to the original path it was deleted from. */
int rb_restore(const char *binid);

/* Permanently remove every item in the Bin and clear the index — this frees the
 * clusters. Returns 0 if the Bin is now empty, else the first -errno hit (e.g.
 * -27 EFBIG for an item whose chain exceeds the permanent-erase cap; that item
 * stays in the Bin and its index line is kept). */
int rb_empty(void);

/* Enumerate the Bin for a UI: `cb` is called once per item with its bin id and
 * the original path recorded at delete time. Returns the item count, or a
 * negative -errno on a read error. */
int rb_list(void (*cb)(void *ctx, const char *binid, const char *origpath), void *ctx);

#endif /* RECYCLE_BIN_H */
