#!/usr/bin/env python3
"""
v0.5 G-D — FAT16 read-only reader integration test (QEMU, real IDE disk).

The QEMU-side acceptance gate for the block layer + FAT16 reader. It authors a
real FAT16 volume with mtools (via make_fat_image.py — the SAME generator the
host unit test parses), attaches it as the primary-master IDE disk, boots the ISO
headless, and lets the kernel's polled storage_selftest() classify LBA 0 as FAT16
and run fat_selftest(): mount, list the root directory, read HELLO.TXT, and read
the multi-cluster BIG.DAT. The harness then verifies, from the OUTSIDE, things the
kernel cannot fake:

  1. mount + root listing: the kernel reports FAT16 and lists exactly the three
     known files with the exact sizes the generator wrote;
  2. HELLO.TXT: the literal bytes the kernel echoed off disk equal the known text;
  3. BIG.DAT: the djb2 digest the kernel computed over the 10000 bytes it read
     back equals the digest this harness computes INDEPENDENTLY from the canonical
     content formula — unfakeable proof the whole block->FAT->cluster-chain path
     reassembled a multi-cluster file correctly (the kernel never knows this value);
  4. no new CPU faults: the polled read-only FAT phase must leave the fault trace
     at the unchanged 5x#PF / 2x syscall / 0 #GP/#UD/#DF profile, and boot must
     proceed past it to the later "[kbd] READY" marker.

The pure host mirror of the parsing/reassembly logic is tests/kernel/test_fat.c;
this proves the privileged block-backed mechanism (fat.c) that host test never
links. Anti-corruption: fat_selftest only ever READS — it must not write to the
FAT volume (the write test is the blank-disk path, exercised by ata_pio_test.py).

Run from the repo root inside WSL:  python3 tests/integration/fat_read_test.py
Requires: qemu-system-x86_64 + mtools (mformat/mcopy) on PATH, and
          build/buddy-os.iso already built.
"""

import os
import re
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import make_fat_image as fatgen  # noqa: E402  (canonical content + image author)

ISO        = "build/buddy-os.iso"
SERIAL_LOG = "/tmp/serial_fat.log"
INT_LOG    = "/tmp/qemu_fat_int.log"
FAT_IMG    = "/tmp/fat_read.img"


def djb2_64(data):
    """djb2 over `data`, in 64-bit modular arithmetic — byte-exact mirror of the
    kernel's loop (h = h*33 + byte, seeded 5381, wrapping at 2**64)."""
    h = 5381
    for b in data:
        h = ((h * 33) + b) & 0xFFFFFFFFFFFFFFFF
    return h


def _rm(path):
    try:
        os.unlink(path)
    except FileNotFoundError:
        pass


def wait_for(predicate, timeout, interval=0.1):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if predicate():
            return True
        time.sleep(interval)
    return False


def serial_contains(marker):
    try:
        with open(SERIAL_LOG, "r", errors="replace") as f:
            return marker in f.read()
    except FileNotFoundError:
        return False


def fail(msg):
    print("FAIL: " + msg)
    return 1


def main():
    if not os.path.exists(ISO):
        return fail("ISO not found at %s — run `make iso CC=gcc LD=gcc` first" % ISO)

    for p in (SERIAL_LOG, INT_LOG):
        _rm(p)

    # Author the FAT16 disk with mtools (the independent, canonical filesystem).
    try:
        files = fatgen.build_image(FAT_IMG, 16)
    except Exception as e:  # noqa: BLE001
        return fail("could not author the FAT16 image (mtools installed?): %s" % e)
    print("[harness] authored FAT16 image %s with %s"
          % (FAT_IMG, ", ".join("%s=%d" % (n, len(d)) for n, d in files.items())))

    qemu = subprocess.Popen(
        [
            "qemu-system-x86_64",
            "-cdrom", ISO,
            # Force CD-ROM boot: the FAT image carries a 0x55AA boot signature at
            # LBA 0, so SeaBIOS would otherwise try to boot the (non-bootable) hard
            # disk instead of our ISO. (ata_pio_test.py needs no such flag — its
            # zero-filled scratch image has no boot signature.)
            "-boot", "d",
            "-drive", "file=%s,if=ide,index=0,format=raw" % FAT_IMG,
            "-serial", "file:%s" % SERIAL_LOG,
            "-d", "int", "-D", INT_LOG,
            "-accel", "tcg", "-display", "none",
            "-no-reboot", "-no-shutdown", "-m", "256M",
        ],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )

    try:
        if not wait_for(lambda: serial_contains("[kbd] READY"), 45):
            return fail("boot never reached the post-storage '[kbd] READY' marker "
                        "(the FAT phase may have wedged the boot)")
        time.sleep(0.5)  # let the FAT serial lines flush to the file
    finally:
        qemu.terminate()
        try:
            qemu.wait(timeout=5)
        except subprocess.TimeoutExpired:
            qemu.kill()

    with open(SERIAL_LOG, "r", errors="replace") as f:
        serial = f.read()
    with open(INT_LOG, "r", errors="replace") as f:
        intlog = f.read()

    ok = True

    # The disk must have been seen and classified as FAT (not SKIP, not blank).
    if "SKIP" in serial and "skipped, no disk" in serial:
        return fail("kernel reported SKIP — the FAT disk was NOT seen on the "
                    "primary master (check the -drive if=ide,index=0 mapping)")
    if "write-then-read-back" in serial:
        ok = fail("kernel ran the WRITE test on a FAT volume — anti-corruption "
                  "classification failed (LBA 0 should parse as FAT16)") == 0

    # 1. mount + root listing with exact sizes.
    if "[fat] mount ok: FAT16" not in serial:
        ok = fail("kernel did not report a successful FAT16 mount") == 0
    else:
        print("[harness] kernel mounted the volume as FAT16")

    expect = {
        "HELLO.TXT": len(fatgen.HELLO_TEXT),
        "MAGIC.BIN": len(fatgen.MAGIC_DATA),
        "BIG.DAT":   fatgen.BIG_LEN,
    }
    for name, size in expect.items():
        pat = r"\[fat\] root: %s\s+size=%d" % (re.escape(name), size)
        if not re.search(pat, serial):
            ok = fail("root listing missing '%s' with size=%d" % (name, size)) == 0
    if ok:
        print("[harness] root directory listed HELLO.TXT/MAGIC.BIN/BIG.DAT with exact sizes")

    # 2. HELLO.TXT: the literal bytes the kernel echoed equal the known text.
    hello_text = fatgen.HELLO_TEXT.decode("ascii").rstrip("\n")
    if hello_text not in serial:
        ok = fail("kernel did not echo HELLO.TXT's exact content %r" % hello_text) == 0
    else:
        print("[harness] HELLO.TXT content echoed byte-for-byte from disk")

    # 3. BIG.DAT: kernel-computed djb2 == independently-computed djb2.
    want_digest = djb2_64(fatgen.big_bytes())
    m = re.search(r"\[fat\] BIG\.DAT \((\d+) bytes\) djb2=(0x[0-9a-f]{16})", serial)
    if not m:
        ok = fail("no BIG.DAT djb2 line on serial") == 0
    else:
        got_len = int(m.group(1))
        got_digest = int(m.group(2), 16)
        if got_len != fatgen.BIG_LEN:
            ok = fail("BIG.DAT length %d != expected %d" % (got_len, fatgen.BIG_LEN)) == 0
        elif got_digest != want_digest:
            ok = fail("BIG.DAT djb2 mismatch: kernel=0x%016x expected=0x%016x "
                      "(the cluster chain was not reassembled correctly)"
                      % (got_digest, want_digest)) == 0
        else:
            print("[harness] BIG.DAT djb2=0x%016x matches independent digest over "
                  "%d bytes — multi-cluster FAT16 chain reassembled correctly"
                  % (got_digest, got_len))

    # Kernel's own verdict.
    if "[fat] v0.5 G-D FAT16 reader self-test: PASS" not in serial:
        ok = fail("kernel FAT self-test did not report PASS") == 0

    # 4. Fault trace: the read-only FAT phase must add no faults, chain intact
    #    (5x#PF: 1 VMM demand + 4 F-F; 2x syscall; no GP/UD/DF).
    def vcount(vec):
        return len(re.findall(r"v=%s" % vec, intlog))

    pf, sc = vcount("0e"), vcount("80")
    gp, ud, df = vcount("0d"), vcount("06"), vcount("08")
    if pf != 5 or sc != 2:
        ok = fail("unexpected fault profile: v=0e=%d (want 5), v=80=%d (want 2)" % (pf, sc)) == 0
    elif gp or ud or df:
        ok = fail("FAT phase introduced CPU faults: v=0d=%d v=06=%d v=08=%d" % (gp, ud, df)) == 0
    else:
        print("[harness] -d int trace: 5x#PF, 2x syscall, 0x#GP/#UD/#DF — FAT added no faults")

    if ok:
        print("PASS: FAT16 mount + root listing + file reads (incl. multi-cluster) "
              "verified end-to-end in QEMU")
        return 0
    return 1


if __name__ == "__main__":
    sys.exit(main())
