#!/usr/bin/env python3
"""
tests/integration/make_fat_image.py — author real FAT16 images for G-D/G-E tests.

Single source of truth for the FAT test filesystems. Builds bare (unpartitioned)
FAT16 volumes with mtools' `mformat`, then copies in known files with
DETERMINISTIC content via `mcopy`. Two images:

  - build_image(): the G-D READ fixture — three known files (HELLO.TXT, MAGIC.BIN,
    BIG.DAT). Used by the host unit test (tests/kernel/test_fat.c) and the QEMU
    read test (tests/integration/fat_read_test.py). Carries NO SCRATCH.TAG, so the
    kernel classifies it read-only and never writes to it.

  - build_scratch_image(): the G-E WRITE fixture — a SCRATCH.TAG marker (the
    on-disk write-authorization the kernel requires before it will create files)
    plus a pre-existing KEEP.TXT the writer must NOT clobber. The kernel, at boot,
    CREATES WHELLO.TXT and WROTE.DAT on it; fat_write_test.py then mounts the
    resulting image with mtools AFTER the run and cross-checks all four files.

The images are authored by mtools (the canonical DOS-filesystem userspace tool),
NOT by our own FAT encoder — so a passing reader/writer is validated against an
independently-produced (and independently-verified) filesystem, not a
self-consistent fixture (rule 3).

The content formulas below are the contract; test_fat.c, test_fat_write.c,
fat_read_test.py and fat_write_test.py recompute them independently, and the
kernel's WHELLO.TXT/WROTE.DAT must match byte-for-byte. Keep them all in sync.

Usage:  python3 tests/integration/make_fat_image.py <out.img> [size_mib=16] [--scratch]
Requires: mtools (mformat, mcopy) on PATH.
"""

import subprocess
import sys

# ---- G-D read fixture content (the contract; duplicated in test_fat.c) ----
HELLO_NAME = "HELLO.TXT"
HELLO_TEXT = b"Hello from Buddy OS G-D FAT16 reader!\n"   # 38 bytes, one cluster

MAGIC_NAME = "MAGIC.BIN"
MAGIC_DATA = b"BUDDYFAT"                                   # 8 bytes

BIG_NAME = "BIG.DAT"
BIG_LEN  = 10000                                           # forces a multi-cluster chain

# ---- G-E write fixture content (the contract; mirrored in the kernel + tests) ----
# Pre-existing files the generator writes; the kernel must find SCRATCH.TAG (its
# write authorization) and leave KEEP.TXT untouched.
SCRATCH_TAG_NAME = "SCRATCH.TAG"
SCRATCH_TAG_DATA = b"BUDDY-SCRATCH-WRITE-OK\n"             # presence is the signal
KEEP_NAME = "KEEP.TXT"
KEEP_DATA = b"pre-existing file the G-E writer must not clobber\n"

# Files the KERNEL creates at boot (byte-for-byte identical strings/formulas in
# kernel/core/kernel_main.c fat_write_selftest). The write harness reads these
# back with mtools after the run to confirm they are real on-disk FAT.
WHELLO_NAME = "WHELLO.TXT"
WHELLO_TEXT = b"Buddy OS G-E wrote this file.\n"           # == kernel `whello`
WROTE_NAME  = "WROTE.DAT"
WROTE_LEN   = 6000                                         # multi-cluster at 1-sector clusters

# File the KERNEL creates at boot THROUGH THE MINIMAL VFS (vfs_open/write/close in
# kernel/core/kernel_main.c vfs_selftest), proving the VFS write path end-to-end.
# Same byte-for-byte formula on both sides; vfs_test.py recomputes it to check the
# in-boot read-back digest and the post-run mtools extraction.
VFS_TXT_NAME = "VFS.TXT"
VFS_TXT_LEN  = 3000                                        # multi-cluster via the VFS


def vfs_txt_bytes():
    """VFS.TXT content: byte[i] = (i*53 + 17) & 0xFF, VFS_TXT_LEN bytes. The kernel
    stages exactly this through vfs_write and commits it on vfs_close; the harness
    recomputes it to cross-check the in-boot VFS read-back digest and the post-run
    mtools extraction of the VFS-created file."""
    return bytes((i * 53 + 17) & 0xFF for i in range(VFS_TXT_LEN))


def big_bytes():
    """BIG.DAT content: byte[i] = (i*31 + 7) & 0xFF. Spans ~20 512-byte clusters,
    so reading it back correctly proves FAT16 cluster-CHAIN following, not just a
    single-cluster read."""
    return bytes((i * 31 + 7) & 0xFF for i in range(BIG_LEN))


def wrote_bytes():
    """WROTE.DAT content: byte[i] = (i*37 + 11) & 0xFF, WROTE_LEN bytes. The kernel
    writes exactly this; the harness recomputes it to cross-check both the in-boot
    read-back digest and the post-run mtools extraction."""
    return bytes((i * 37 + 11) & 0xFF for i in range(WROTE_LEN))


def _author(out_path, size_mib, files):
    """Zero-fill a fresh image, mformat it FAT16, and mcopy `files` (a dict of
    name->bytes) into the root. Returns `files`."""
    import os

    with open(out_path, "wb") as f:
        f.truncate(size_mib * 1024 * 1024)

    # mformat with no -F picks FAT12/16 by cluster count; at >= a few MiB with the
    # default 1-sector clusters that is FAT16 (asserted by the consumers).
    subprocess.run(["mformat", "-i", out_path, "-v", "BUDDYFS16"], check=True)

    tmp = out_path + ".d"
    os.makedirs(tmp, exist_ok=True)
    for name, data in files.items():
        p = os.path.join(tmp, name)
        with open(p, "wb") as f:
            f.write(data)
        subprocess.run(["mcopy", "-i", out_path, p, "::/" + name], check=True)
        os.unlink(p)
    os.rmdir(tmp)
    return files


def build_image(out_path, size_mib=16):
    """G-D read fixture: the three known files, no write marker."""
    return _author(out_path, size_mib, {
        HELLO_NAME: HELLO_TEXT,
        MAGIC_NAME: MAGIC_DATA,
        BIG_NAME:   big_bytes(),
    })


def build_scratch_image(out_path, size_mib=16):
    """G-E write fixture: the SCRATCH.TAG authorization marker + a pre-existing
    KEEP.TXT. The kernel creates WHELLO.TXT/WROTE.DAT into the free space at boot."""
    return _author(out_path, size_mib, {
        SCRATCH_TAG_NAME: SCRATCH_TAG_DATA,
        KEEP_NAME:        KEEP_DATA,
    })


def main(argv):
    if len(argv) < 2:
        print("usage: make_fat_image.py <out.img> [size_mib=16] [--scratch]", file=sys.stderr)
        return 2
    scratch = "--scratch" in argv
    pos = [a for a in argv[1:] if not a.startswith("--")]
    out = pos[0]
    size = int(pos[1]) if len(pos) > 1 else 16
    files = build_scratch_image(out, size) if scratch else build_image(out, size)
    
    import os
    if os.path.exists("user/init.elf"):
        subprocess.run(["mcopy", "-i", out, "user/init.elf", "::/INIT.ELF"], check=True)
        files["INIT.ELF"] = open("user/init.elf", "rb").read()

    if os.path.exists("user/sutra_test.elf"):
        subprocess.run(["mcopy", "-i", out, "user/sutra_test.elf", "::/SUTRA.ELF"], check=True)
        files["SUTRA.ELF"] = open("user/sutra_test.elf", "rb").read()
    if os.path.exists("user/child.elf"):

        subprocess.run(["mcopy", "-i", out, "user/child.elf", "::/CHILD.ELF"], check=True)
        files["CHILD.ELF"] = open("user/child.elf", "rb").read()

    kind = "scratch/write" if scratch else "read"
    print("authored FAT16 %s image %s (%d MiB) with:" % (kind, out, size))
    for name, data in files.items():
        print("  %-12s %6d bytes" % (name, len(data)))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
