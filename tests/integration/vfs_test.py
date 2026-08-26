#!/usr/bin/env python3
"""
v0.5 G-E — minimal VFS integration test (QEMU, real IDE disk + mtools).

The QEMU-side acceptance gate for the minimal VFS (kernel/fs/vfs.c: the
open/read/write/close handle API + mount table over the FAT16 mechanism). It boots
the SAME authorized scratch volume fat_write_test.py uses (SCRATCH.TAG marker +
pre-existing KEEP.TXT); the kernel runs fat_write_selftest() first (creating
WHELLO.TXT/WROTE.DAT), then vfs_selftest() on the very same volume:

  1. mount the volume at "/" (rc=0);
  2. STREAM-read /WROTE.DAT through vfs_read's advancing byte cursor and digest it
     — proving the VFS read path returns the identical bytes the raw FAT writer laid
     down (same 6000-byte djb2 this harness recomputes from the canonical formula);
  3. CREATE /VFS.TXT entirely THROUGH THE VFS — vfs_open(O_CREAT|O_WRONLY), several
     vfs_write chunks staged in RAM, vfs_close committing the whole file — then
     re-open it read-only and stream it back for a second digest.

Two independent layers of proof, neither of which the kernel can fake:

  A. IN-BOOT round-trip (the kernel reads back through the VFS what it wrote through
     the VFS): mount rc=0; WROTE.DAT stream digest over exactly 6000 bytes; VFS.TXT
     close rc=0; VFS.TXT read-back digest over exactly 3000 bytes == the digest THIS
     harness computes from the formula; the kernel's own PASS verdict; and the fault
     trace unchanged at 5x#PF / 2x syscall / 0 #GP/#UD/#DF (all VFS I/O is polled PIO
     into mapped kernel BSS — it must add no faults over the write test's profile).

  B. POST-RUN, host-side, INDEPENDENT confirmation with mtools (an external FAT
     stack that never ran in the kernel): the VFS-created VFS.TXT extracts and equals
     the formula byte-for-byte (the create-on-close committed a real on-disk file),
     AND the pre-existing WROTE.DAT and KEEP.TXT are still intact (creating VFS.TXT
     allocated only free clusters and clobbered nothing).

The pure host mirror of the VFS path/flag/fd logic and the ranged-read arithmetic is
tests/kernel/test_vfs.c; this proves the block-backed mechanism that host test never
links, end-to-end.

Run from the repo root inside WSL:  python3 tests/integration/vfs_test.py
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
SERIAL_LOG = "/tmp/serial_vfs.log"
INT_LOG    = "/tmp/qemu_vfs_int.log"
FAT_IMG    = "/tmp/vfs_test.img"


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
    out = "/tmp/vx_" + name.replace(".", "_")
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

    # Same scratch disk as fat_write_test.py: SCRATCH.TAG authorization + a
    # pre-existing KEEP.TXT. The kernel creates WHELLO.TXT/WROTE.DAT (fat writer)
    # and then VFS.TXT (through the VFS) into the free space.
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
                        "(the VFS self-test may have wedged the boot)")
        time.sleep(0.5)  # let the VFS serial lines flush to the file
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

    # The write path (hence the VFS test that follows it) must have been taken.
    if "SKIP" in serial and "skipped, no disk" in serial:
        return fail("kernel reported SKIP — the FAT disk was NOT seen on the "
                    "primary master (check the -drive if=ide,index=0 mapping)")
    if "[fat] SCRATCH.TAG present" not in serial:
        return fail("kernel did not detect SCRATCH.TAG / did not reach the VFS "
                    "self-test (the read path may have been taken instead)")

    # --- Layer A: in-boot VFS round-trip --------------------------------------
    # 1. mount "/" succeeded.
    if not re.search(r'\[vfs\] mount "/" -> FAT16: rc=0(\s|$)', serial):
        ok = fail("VFS did not mount the volume at \"/\" with rc=0") == 0
    else:
        print('[harness] VFS mounted the volume at "/" (rc=0)')

    # 2. WROTE.DAT streamed back through the VFS read cursor == independent digest.
    want_wrote = djb2_64(fatgen.wrote_bytes())
    m = re.search(r"\[vfs\] WROTE\.DAT stream-read \((\d+) bytes\) djb2=(0x[0-9a-f]{16})", serial)
    if not m:
        ok = fail("no VFS WROTE.DAT stream-read djb2 line on serial") == 0
    else:
        got_len = int(m.group(1))
        got_digest = int(m.group(2), 16)
        if got_len != fatgen.WROTE_LEN:
            ok = fail("VFS WROTE.DAT stream length %d != %d" % (got_len, fatgen.WROTE_LEN)) == 0
        elif got_digest != want_wrote:
            ok = fail("VFS WROTE.DAT stream djb2 mismatch: vfs=0x%016x expected=0x%016x "
                      "(the VFS read cursor did not return the bytes the FAT writer laid down)"
                      % (got_digest, want_wrote)) == 0
        else:
            print("[harness] VFS stream-read WROTE.DAT djb2=0x%016x over %d bytes — matches the "
                  "raw-FAT digest (VFS read path returns identical bytes)" % (got_digest, got_len))

    # 3. VFS.TXT created THROUGH the VFS: close (commit) returned rc=0.
    m = re.search(r"\[vfs\] create\+write /VFS\.TXT \(\d+ bytes via vfs_write chunks\): close rc=(-?\d+)", serial)
    if not m:
        ok = fail("no VFS.TXT create+write close-rc line on serial") == 0
    elif m.group(1) != "0":
        ok = fail("VFS.TXT commit-on-close failed rc=%s" % m.group(1)) == 0
    else:
        print("[harness] VFS created /VFS.TXT through vfs_open/write/close (close rc=0)")

    # 4. VFS.TXT read back through the VFS == independent digest, exactly 3000 bytes.
    want_vfs = djb2_64(fatgen.vfs_txt_bytes())
    m = re.search(r"\[vfs\] VFS\.TXT read-back \((\d+) bytes\) djb2=(0x[0-9a-f]{16})", serial)
    if not m:
        ok = fail("no VFS.TXT read-back djb2 line on serial") == 0
    else:
        got_len = int(m.group(1))
        got_digest = int(m.group(2), 16)
        if got_len != fatgen.VFS_TXT_LEN:
            ok = fail("VFS.TXT read-back length %d != %d" % (got_len, fatgen.VFS_TXT_LEN)) == 0
        elif got_digest != want_vfs:
            ok = fail("VFS.TXT read-back djb2 mismatch: vfs=0x%016x expected=0x%016x "
                      "(the VFS-created file did not read back intact)"
                      % (got_digest, want_vfs)) == 0
        else:
            print("[harness] VFS.TXT in-boot read-back djb2=0x%016x matches independent digest "
                  "over %d bytes" % (got_digest, got_len))

    # Kernel's own verdict.
    if "[vfs] v0.5 G-E minimal VFS self-test: PASS" not in serial:
        ok = fail("kernel VFS self-test did not report PASS") == 0

    # 5. Fault trace: the VFS phase must add no faults over the write test's profile.
    def vcount(vec):
        return len(re.findall(r"v=%s" % vec, intlog))

    pf, sc = vcount("0e"), vcount("80")
    gp, ud, df = vcount("0d"), vcount("06"), vcount("08")
    if pf != 5 or sc != 2:
        ok = fail("unexpected fault profile: v=0e=%d (want 5), v=80=%d (want 2) — the VFS "
                  "self-test changed the fault trace; root-cause it (rule 7)" % (pf, sc)) == 0
    elif gp or ud or df:
        ok = fail("VFS phase introduced CPU faults: v=0d=%d v=06=%d v=08=%d" % (gp, ud, df)) == 0
    else:
        print("[harness] -d int trace: 5x#PF, 2x syscall, 0x#GP/#UD/#DF — VFS added no faults")

    # --- Layer B: post-run INDEPENDENT mtools cross-check ---------------------
    # The VFS-created file must be real on-disk FAT to an external stack, and the
    # pre-existing files must have survived its creation.
    got = mtools_read(FAT_IMG, "VFS.TXT")
    if got is None:
        ok = fail("mtools (mcopy) could NOT read VFS.TXT back from the image — the file "
                  "the VFS created is not valid to an external FAT stack") == 0
    elif got != fatgen.vfs_txt_bytes():
        ok = fail("mtools-extracted VFS.TXT differs from the canonical formula "
                  "(got %d bytes)" % len(got)) == 0
    else:
        print("[harness] mtools extracted VFS.TXT (%d bytes) — byte-identical to the formula "
              "(independent on-disk confirmation the VFS created real FAT)" % len(got))

    got = mtools_read(FAT_IMG, "WROTE.DAT")
    if got is None:
        ok = fail("WROTE.DAT is GONE after the VFS phase — creating VFS.TXT clobbered it") == 0
    elif got != fatgen.wrote_bytes():
        ok = fail("WROTE.DAT was CORRUPTED by the VFS phase (got %d bytes)" % len(got)) == 0
    else:
        print("[harness] pre-existing WROTE.DAT survived VFS.TXT creation byte-for-byte")

    got = mtools_read(FAT_IMG, "KEEP.TXT")
    if got is None:
        ok = fail("KEEP.TXT is GONE after the VFS phase — creating VFS.TXT clobbered it") == 0
    elif got != fatgen.KEEP_DATA:
        ok = fail("KEEP.TXT was CORRUPTED by the VFS phase (got %r)" % got) == 0
    else:
        print("[harness] pre-existing KEEP.TXT survived VFS.TXT creation byte-for-byte")

    if ok:
        print("PASS: minimal VFS verified end-to-end in QEMU — mount, streaming read, "
              "create-through-close, in-boot read-back AND independent post-run mtools "
              "cross-check, pre-existing files preserved")
        return 0
    return 1


if __name__ == "__main__":
    sys.exit(main())
