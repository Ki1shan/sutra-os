#!/usr/bin/env python3
"""
v0.5 G-E — FAT16 create/write integration test (QEMU, real IDE disk + mtools).

The QEMU-side acceptance gate for the FAT16 WRITER (fat_create_file in fat.c). It
authors a real FAT16 volume with mtools that carries the SCRATCH.TAG write-
authorization marker and a pre-existing KEEP.TXT, attaches it as the primary-master
IDE disk, boots the ISO headless, and lets the kernel's polled storage_selftest()
classify LBA 0 as FAT16, detect SCRATCH.TAG, and run fat_write_selftest(): CREATE
WHELLO.TXT and WROTE.DAT, then read each back in the SAME boot.

Two independent layers of proof, neither of which the kernel can fake:

  A. IN-BOOT round-trip (the kernel reads back what it just wrote):
       1. the write path was actually taken (SCRATCH.TAG detected, not the read path);
       2. both creates returned rc=0;
       3. WHELLO.TXT read-back equals the known text;
       4. WROTE.DAT read-back djb2 (6000 bytes) equals the digest THIS harness
          computes independently from the canonical formula;
       5. no new CPU faults: the write phase leaves the fault trace at the unchanged
          5x#PF / 2x syscall / 0 #GP/#UD/#DF profile and boot reaches "[kbd] READY".

  B. POST-RUN, host-side, INDEPENDENT confirmation the on-disk FAT is real (the
     heart of the G-E gate — a self-consistent in-RAM FAT is not enough): AFTER
     QEMU exits, this harness mounts the resulting image with mtools (an external
     FAT implementation that never ran in the kernel) and:
       6. extracts WROTE.DAT and byte-compares it to the formula;
       7. extracts WHELLO.TXT and byte-compares it to the known text;
       8. extracts the pre-existing KEEP.TXT and confirms the writer did NOT
          clobber it (allocation/commit stayed within free space).

The pure host mirror of the write logic is tests/kernel/test_fat_write.c; this
proves the privileged block-backed mechanism (fat.c) that host test never links,
and mtools (B) proves the bytes are a real, independently-parseable filesystem.

Run from the repo root inside WSL:  python3 tests/integration/fat_write_test.py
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
SERIAL_LOG = "/tmp/serial_fat_write.log"
INT_LOG    = "/tmp/qemu_fat_write_int.log"
FAT_IMG    = "/tmp/fat_write.img"


def djb2_64(data):
    """djb2 over `data`, 64-bit modular — byte-exact mirror of the kernel loop
    (h = h*33 + byte, seeded 5381, wrapping at 2**64)."""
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


def mtools_read(img, name):
    """Extract ::/name from the FAT image with mcopy (an external FAT stack).
    Returns the file bytes, or None if mcopy could not read it."""
    out = "/tmp/mx_" + name.replace(".", "_")
    _rm(out)
    r = subprocess.run(["mcopy", "-n", "-i", img, "::/" + name, out],
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if r.returncode != 0 or not os.path.exists(out):
        return None
    with open(out, "rb") as f:
        data = f.read()
    _rm(out)
    return data


def fail(msg):
    print("FAIL: " + msg)
    return 1


def main():
    if not os.path.exists(ISO):
        return fail("ISO not found at %s — run `make iso CC=gcc LD=gcc` first" % ISO)

    for p in (SERIAL_LOG, INT_LOG):
        _rm(p)

    # Author the FAT16 scratch disk with mtools: SCRATCH.TAG (write authorization)
    # + a pre-existing KEEP.TXT the writer must leave untouched.
    try:
        files = fatgen.build_scratch_image(FAT_IMG, 16)
    except Exception as e:  # noqa: BLE001
        return fail("could not author the FAT16 scratch image (mtools installed?): %s" % e)
    print("[harness] authored FAT16 scratch image %s with %s"
          % (FAT_IMG, ", ".join("%s=%d" % (n, len(d)) for n, d in files.items())))

    qemu = subprocess.Popen(
        [
            "qemu-system-x86_64",
            "-cdrom", ISO,
            # Force CD-ROM boot (the FAT image has a 0x55AA signature at LBA 0).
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
                        "(the FAT write phase may have wedged the boot)")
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

    # The disk must have been seen (not SKIP) and the WRITE path taken.
    if "SKIP" in serial and "skipped, no disk" in serial:
        return fail("kernel reported SKIP — the FAT disk was NOT seen on the "
                    "primary master (check the -drive if=ide,index=0 mapping)")
    if "[fat] SCRATCH.TAG present" not in serial:
        return fail("kernel did not detect SCRATCH.TAG / did not run the G-E write "
                    "self-test (the read path may have been taken instead)")
    print("[harness] kernel detected SCRATCH.TAG and entered the G-E write self-test")

    # --- Layer A: in-boot round-trip ------------------------------------------
    if "[fat] mount ok: FAT16" not in serial:
        ok = fail("kernel did not report a successful FAT16 mount") == 0

    # 2. both creates returned rc=0.
    m = re.search(r"\[fat\] create WHELLO\.TXT \(\d+ bytes\): rc=(-?\d+)", serial)
    if not m:
        ok = fail("no WHELLO.TXT create result on serial") == 0
    elif m.group(1) != "0":
        ok = fail("WHELLO.TXT create failed rc=%s" % m.group(1)) == 0

    m = re.search(r"\[fat\] create WROTE\.DAT \(6000 bytes\): rc=(-?\d+)", serial)
    if not m:
        ok = fail("no WROTE.DAT create result on serial") == 0
    elif m.group(1) != "0":
        ok = fail("WROTE.DAT create failed rc=%s" % m.group(1)) == 0
    if ok:
        print("[harness] both creates reported rc=0 (WHELLO.TXT, WROTE.DAT)")

    # 3. WHELLO.TXT read-back content echoed byte-for-byte.
    whello_text = fatgen.WHELLO_TEXT.decode("ascii").rstrip("\n")
    if ("[fat] WHELLO.TXT read-back" not in serial) or (whello_text not in serial):
        ok = fail("kernel did not echo WHELLO.TXT's exact content %r" % whello_text) == 0
    else:
        print("[harness] WHELLO.TXT read back in-boot with exact content")

    # 4. WROTE.DAT read-back djb2 == independent digest, over exactly 6000 bytes.
    want_digest = djb2_64(fatgen.wrote_bytes())
    m = re.search(r"\[fat\] WROTE\.DAT read-back \((\d+) bytes\) djb2=(0x[0-9a-f]{16})", serial)
    if not m:
        ok = fail("no WROTE.DAT read-back djb2 line on serial") == 0
    else:
        got_len = int(m.group(1))
        got_digest = int(m.group(2), 16)
        if got_len != fatgen.WROTE_LEN:
            ok = fail("WROTE.DAT read-back length %d != %d" % (got_len, fatgen.WROTE_LEN)) == 0
        elif got_digest != want_digest:
            ok = fail("WROTE.DAT djb2 mismatch: kernel=0x%016x expected=0x%016x "
                      "(the written cluster chain did not read back intact)"
                      % (got_digest, want_digest)) == 0
        else:
            print("[harness] WROTE.DAT in-boot read-back djb2=0x%016x matches independent "
                  "digest over %d bytes" % (got_digest, got_len))

    # Kernel's own verdict.
    if "[fat] v0.5 G-E FAT16 writer self-test: PASS" not in serial:
        ok = fail("kernel FAT write self-test did not report PASS") == 0

    # 5. Fault trace: the write phase must add no faults (all polled PIO).
    def vcount(vec):
        return len(re.findall(r"v=%s" % vec, intlog))

    pf, sc = vcount("0e"), vcount("80")
    gp, ud, df = vcount("0d"), vcount("06"), vcount("08")
    if pf != 5 or sc != 2:
        ok = fail("unexpected fault profile: v=0e=%d (want 5), v=80=%d (want 2)" % (pf, sc)) == 0
    elif gp or ud or df:
        ok = fail("FAT write phase introduced CPU faults: v=0d=%d v=06=%d v=08=%d" % (gp, ud, df)) == 0
    else:
        print("[harness] -d int trace: 5x#PF, 2x syscall, 0x#GP/#UD/#DF — write added no faults")

    # --- Layer B: post-run INDEPENDENT mtools cross-check ---------------------
    # mtools is an external FAT implementation that never ran in the kernel; if it
    # can extract these files with the exact bytes, the on-disk FAT the kernel
    # wrote is real, not merely self-consistent in RAM.
    got = mtools_read(FAT_IMG, "WROTE.DAT")
    if got is None:
        ok = fail("mtools (mcopy) could NOT read WROTE.DAT back from the written "
                  "image — the on-disk FAT the kernel wrote is not valid to an "
                  "external FAT stack") == 0
    elif got != fatgen.wrote_bytes():
        ok = fail("mtools-extracted WROTE.DAT differs from the canonical formula "
                  "(got %d bytes)" % len(got)) == 0
    else:
        print("[harness] mtools extracted WROTE.DAT (%d bytes) — byte-identical to the "
              "formula (independent on-disk confirmation)" % len(got))

    got = mtools_read(FAT_IMG, "WHELLO.TXT")
    if got is None:
        ok = fail("mtools could not read WHELLO.TXT back from the written image") == 0
    elif got != fatgen.WHELLO_TEXT:
        ok = fail("mtools-extracted WHELLO.TXT differs from the known text (got %r)" % got) == 0
    else:
        print("[harness] mtools extracted WHELLO.TXT — byte-identical to the known text")

    # 8. the pre-existing KEEP.TXT must have survived the writes intact.
    got = mtools_read(FAT_IMG, "KEEP.TXT")
    if got is None:
        ok = fail("KEEP.TXT is GONE after the write phase — the writer clobbered a "
                  "pre-existing file") == 0
    elif got != fatgen.KEEP_DATA:
        ok = fail("KEEP.TXT was CORRUPTED by the write phase (got %r)" % got) == 0
    else:
        print("[harness] pre-existing KEEP.TXT survived the writes byte-for-byte")

    if ok:
        print("PASS: FAT16 create/write verified end-to-end in QEMU — in-boot "
              "round-trip AND independent post-run mtools cross-check, pre-existing "
              "file preserved")
        return 0
    return 1


if __name__ == "__main__":
    sys.exit(main())
