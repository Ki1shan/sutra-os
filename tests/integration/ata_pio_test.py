#!/usr/bin/env python3
"""
v0.5 G-C — ATA PIO block-driver integration test (QEMU, raw IDE disk).

This is the QEMU-side acceptance gate for the ATA driver. It attaches a freshly
zero-filled raw image as the primary-master IDE disk (`-drive if=ide,index=0`),
boots the real ISO headless, and lets the kernel's polled ata_selftest() run:
IDENTIFY the disk, then WRITE a known 512-byte pattern to a scratch LBA and READ
it back, verifying byte-for-byte on serial. The harness then verifies, from the
OUTSIDE, three independent things the kernel cannot fake:

  1. IDENTIFY read the real geometry: the model string is non-empty and the
     reported sector count equals the attached image's real size in sectors;
  2. the write actually reached the BACKING STORE, not just RAM: the harness
     reads the raw image file at the scratch LBA's byte offset and confirms the
     exact "BUDDYATA"+computed pattern the kernel wrote is physically there;
  3. the ATA phase introduced no CPU faults and the boot proceeded past it
     cleanly (the `-d int` trace shows the unchanged 5×#PF / 2×syscall profile
     and zero #GP/#UD/#DF, and the boot reached the later `[kbd] READY` marker).

The pure host mirror of the parsing/validation logic is tests/kernel/test_ata.c;
this proves the privileged PIO transfer that host test deliberately never touches.

Run from the repo root inside WSL:  python3 tests/integration/ata_pio_test.py
Requires: qemu-system-x86_64 on PATH and build/buddy-os.iso already built.
"""

import os
import re
import subprocess
import sys
import time

ISO         = "build/buddy-os.iso"
SERIAL_LOG  = "/tmp/serial_ata.log"
INT_LOG     = "/tmp/qemu_ata_int.log"
SCRATCH_IMG = "/tmp/ata_scratch.img"

SIZE_BYTES       = 16 * 1024 * 1024        # 16 MiB scratch disk
EXPECTED_SECTORS = SIZE_BYTES // 512       # 32768
MAGIC            = b"BUDDYATA"


def expected_sector_bytes():
    """The exact 512 bytes ata_selftest() writes: a computed per-index pattern,
    with the first 8 bytes overwritten by the MAGIC. Must match kernel_main.c."""
    buf = bytearray((i * 7 + 0x5A) & 0xFF for i in range(512))
    buf[0:8] = MAGIC
    return bytes(buf)


def make_scratch_image():
    """A fresh, zero-filled raw image every run, so a stale pattern from a prior
    run cannot make the on-disk check pass spuriously."""
    with open(SCRATCH_IMG, "wb") as f:
        f.truncate(SIZE_BYTES)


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
    make_scratch_image()

    qemu = subprocess.Popen(
        [
            "qemu-system-x86_64",
            "-cdrom", ISO,
            "-drive", "file=%s,if=ide,index=0,format=raw" % SCRATCH_IMG,
            "-serial", "file:%s" % SERIAL_LOG,
            "-d", "int", "-D", INT_LOG,
            "-accel", "tcg", "-display", "none",
            "-no-reboot", "-no-shutdown", "-m", "256M",
        ],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )

    try:
        # The ATA self-test runs early (masked window). Waiting for the later
        # "[kbd] READY" marker proves the boot ran THROUGH the ATA phase and on
        # into vmm/usermode/ipc without wedging — a fast, disk-independent
        # regression signal (it precedes the keyboard phase's ~20s backstop).
        if not wait_for(lambda: serial_contains("[kbd] READY"), 45):
            return fail("boot never reached the post-ATA '[kbd] READY' marker "
                        "(ATA phase may have wedged the boot)")
        time.sleep(0.5)  # let the ATA serial lines flush to the file
    finally:
        qemu.terminate()
        try:
            qemu.wait(timeout=5)
        except subprocess.TimeoutExpired:
            qemu.kill()

    # ---- verification ----
    with open(SERIAL_LOG, "r", errors="replace") as f:
        serial = f.read()
    with open(INT_LOG, "r", errors="replace") as f:
        intlog = f.read()

    ok = True

    if "SKIP" in serial and "end G-C self-test (skipped" in serial:
        return fail("kernel reported SKIP — the scratch disk was NOT seen on the "
                    "primary master (check the -drive if=ide,index=0 mapping)")

    # 1. IDENTIFY model + geometry.
    m = re.search(r'\[ata\] primary master IDENTIFY: model="([^"]*)" sectors=(\d+)', serial)
    if not m:
        return fail("no IDENTIFY model/sectors line on serial")
    model, sectors = m.group(1), int(m.group(2))
    if not model.strip():
        ok = fail("IDENTIFY model string is empty") == 0
    if sectors != EXPECTED_SECTORS:
        ok = fail("IDENTIFY reported %d sectors, expected %d (16 MiB image)"
                  % (sectors, EXPECTED_SECTORS)) == 0
    else:
        print("[harness] IDENTIFY model=%r sectors=%d (matches the %d-byte image)"
              % (model, sectors, SIZE_BYTES))

    # 2. Kernel's own byte-for-byte round-trip verdict.
    if "write-then-read-back at scratch LBA: 512/512 bytes match => PASS" not in serial:
        ok = fail("kernel did not report a 512/512 write/read-back match") == 0
    if "[ata] G-C ATA PIO block-driver self-test: PASS" not in serial:
        ok = fail("kernel ATA self-test did not report PASS") == 0
    elif ok:
        print("[harness] kernel reported byte-for-byte write/read-back PASS")

    # 3. Independent on-disk confirmation: the exact pattern is physically in the
    #    image file at the scratch LBA (proves the write hit the backing store).
    lba_match = re.search(r"\[ata\] scratch LBA = (\d+) \(file offset (\d+)\)", serial)
    if not lba_match:
        ok = fail("could not parse the scratch LBA / file offset from serial") == 0
    else:
        offset = int(lba_match.group(2))
        with open(SCRATCH_IMG, "rb") as f:
            f.seek(offset)
            on_disk = f.read(512)
        want = expected_sector_bytes()
        if on_disk != want:
            first_bad = next((i for i in range(512) if on_disk[i] != want[i]), -1)
            ok = fail("on-disk bytes at offset %d do not match the written pattern "
                      "(first mismatch at byte %d)" % (offset, first_bad)) == 0
        else:
            print("[harness] raw image at offset %d holds the exact %d-byte pattern "
                  "(magic %r + computed) — the write reached the backing store"
                  % (offset, len(want), MAGIC))

    # 4. Fault trace: the polled ATA phase must add no faults, and the pre-existing
    #    chain must be intact (5×#PF: 1 VMM demand + 4 F-F; 2×syscall; no GP/UD/DF).
    def vcount(vec):
        return len(re.findall(r"v=%s" % vec, intlog))

    pf, sc = vcount("0e"), vcount("80")
    gp, ud, df = vcount("0d"), vcount("06"), vcount("08")
    if pf != 5 or sc != 2:
        ok = fail("unexpected fault profile: v=0e=%d (want 5), v=80=%d (want 2)" % (pf, sc)) == 0
    elif gp or ud or df:
        ok = fail("ATA phase introduced CPU faults: v=0d=%d v=06=%d v=08=%d" % (gp, ud, df)) == 0
    else:
        print("[harness] -d int trace: 5×#PF, 2×syscall, 0×#GP/#UD/#DF — ATA added no faults")

    if ok:
        print("PASS: ATA PIO IDENTIFY + write/read-back verified end-to-end in QEMU")
        return 0
    return 1


if __name__ == "__main__":
    sys.exit(main())
