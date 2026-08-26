#!/usr/bin/env python3
"""
tests/integration/make_fat_image.py — author a real FAT16 image for G-D tests.

Single source of truth for the G-D test filesystem. Builds a bare (unpartitioned)
FAT16 volume with mtools' `mformat`, then copies in three known files with
DETERMINISTIC content via `mcopy`. Used by BOTH:
  - the host unit test (tests/kernel/test_fat.c parses the produced image), and
  - the QEMU integration test (tests/integration/fat_read_test.py attaches it and
    checks the kernel read the files back correctly).

The image is authored by mtools (the canonical DOS-filesystem userspace tool),
NOT by our own FAT encoder — so a passing FAT reader is validated against an
independently-produced filesystem, not a self-consistent fixture (rule 3).

The content formulas below are the contract; test_fat.c and fat_read_test.py
recompute them independently. Keep the three in sync if you ever change them.

Usage:  python3 tests/integration/make_fat_image.py <out.img> [size_mib=16]
Requires: mtools (mformat, mcopy) on PATH.
"""

import subprocess
import sys

# ---- canonical test content (the contract; duplicated in test_fat.c) ----
HELLO_NAME = "HELLO.TXT"
HELLO_TEXT = b"Hello from Buddy OS G-D FAT16 reader!\n"   # 38 bytes, one cluster

MAGIC_NAME = "MAGIC.BIN"
MAGIC_DATA = b"BUDDYFAT"                                   # 8 bytes

BIG_NAME = "BIG.DAT"
BIG_LEN  = 10000                                           # forces a multi-cluster chain


def big_bytes():
    """BIG.DAT content: byte[i] = (i*31 + 7) & 0xFF. Spans ~20 512-byte clusters,
    so reading it back correctly proves FAT16 cluster-CHAIN following, not just a
    single-cluster read."""
    return bytes((i * 31 + 7) & 0xFF for i in range(BIG_LEN))


def build_image(out_path, size_mib=16):
    import os

    # A fresh, zero-filled image every time.
    with open(out_path, "wb") as f:
        f.truncate(size_mib * 1024 * 1024)

    # mformat with no -F picks FAT12/16 by cluster count; at >= a few MiB with
    # the default 1-sector clusters that is FAT16 (asserted by the consumers).
    subprocess.run(["mformat", "-i", out_path, "-v", "BUDDYFS16"], check=True)

    # Write the three known files to temp paths, then mcopy them in.
    tmp = out_path + ".d"
    os.makedirs(tmp, exist_ok=True)
    files = {
        HELLO_NAME: HELLO_TEXT,
        MAGIC_NAME: MAGIC_DATA,
        BIG_NAME:   big_bytes(),
    }
    for name, data in files.items():
        p = os.path.join(tmp, name)
        with open(p, "wb") as f:
            f.write(data)
        subprocess.run(["mcopy", "-i", out_path, p, "::/" + name], check=True)
        os.unlink(p)
    os.rmdir(tmp)

    return files


def main(argv):
    if len(argv) < 2:
        print("usage: make_fat_image.py <out.img> [size_mib=16]", file=sys.stderr)
        return 2
    out = argv[1]
    size = int(argv[2]) if len(argv) > 2 else 16
    files = build_image(out, size)
    print("authored FAT16 image %s (%d MiB) with:" % (out, size))
    for name, data in files.items():
        print("  %-12s %6d bytes" % (name, len(data)))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
