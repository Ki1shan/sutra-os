#!/usr/bin/env python3
"""
Phase B ring-3 SYS_MKDIR integration test (QEMU, real IDE disk + mtools).

vfs_test.py proves the mkdir MECHANISM in kernel context (fat_mkdir_path,
vfs_mkdir) but deliberately stops at "[kbd] READY", which prints BEFORE INIT.ELF is
spawned — so it never exercises the ring-3 syscall path. This harness closes that
gap: it boots ALL the way (INIT.ELF runs as a real ring-3 process holding CAP_ALL),
and INIT issues SYS_MKDIR("/UITEST") through int 0x80. That traverses the ONE path
the kernel self-test cannot reach:

    int 0x80 -> syscall_dispatch -> cap_required_for_syscall(46)==CAP_FS_WRITE
             -> capability check against INIT's caps -> sys_mkdir -> vfs_mkdir
             -> fat_mkdir_path (journalled, SCRATCH.TAG-gated).

Two independent layers, neither of which the kernel can fake:
  A. INIT's own serial marker "[uitest] ring3 SYS_MKDIR /UITEST rc=0" — the syscall
     returned 0 to ring 3 (the capability gate let a CAP_ALL process through and the
     dispatch reached vfs_mkdir).
  B. POST-RUN mtools cross-check: /UITEST is a REAL directory on the disk image to an
     external FAT stack that never ran in the kernel — the ring-3 call wrote genuine
     on-disk structure, not just a serial line. The disk is a COPY authored fresh for
     this run, so /UITEST can only exist if INIT actually created it this boot.

Run from the repo root inside WSL:  python3 tests/integration/mkdir_ring3_test.py
Requires: qemu-system-x86_64 + mtools on PATH, and build/buddy-os.iso already built.
"""

import os
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import make_fat_image as fatgen  # noqa: E402

ISO        = "build/buddy-os.iso"
SERIAL_LOG = "/tmp/serial_mkdir_ring3.log"
FAT_IMG    = "/tmp/mkdir_ring3.img"


def _rm(path):
    try:
        os.unlink(path)
    except FileNotFoundError:
        pass


def wait_for(predicate, timeout, interval=0.2):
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


def mtools_dir_exists(img, name):
    r = subprocess.run(["mdir", "-i", img, "::/" + name],
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    return r.returncode == 0


def fail(msg):
    print("FAIL: " + msg)
    return 1


def main():
    if not os.path.exists(ISO):
        return fail("ISO not found at %s — run `make iso CC=gcc LD=gcc` first" % ISO)
    _rm(SERIAL_LOG)

    # Author via the CLI --scratch path (NOT build_scratch_image()): only the CLI
    # copies the user ELVES, and INIT.ELF must be present or the kernel cannot spawn
    # the ring-3 process this test needs. This is the exact same authored disk the
    # real boot uses (build/disk.img).
    r = subprocess.run(["python3", "tests/integration/make_fat_image.py", FAT_IMG, "16", "--scratch"],
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if r.returncode != 0:
        return fail("could not author the FAT16 scratch image (mtools installed?): %s"
                    % r.stderr.decode(errors="replace"))
    print("[harness] authored fresh FAT16 scratch image %s with the user ELVES (INIT.ELF present)"
          % FAT_IMG)

    # Sanity: /UITEST must NOT exist before boot, so its later presence can only be
    # INIT's ring-3 mkdir this run.
    if mtools_dir_exists(FAT_IMG, "UITEST"):
        return fail("/UITEST already exists on the fresh image — the proof would be vacuous")

    qemu = subprocess.Popen(
        [
            "qemu-system-x86_64",
            "-cdrom", ISO,
            "-boot", "d",
            "-drive", "file=%s,if=ide,index=0,format=raw" % FAT_IMG,
            "-serial", "file:%s" % SERIAL_LOG,
            "-accel", "tcg", "-display", "none",
            "-no-reboot", "-no-shutdown", "-m", "256M",
        ],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )

    try:
        # INIT is spawned after "[kbd] READY"; give the ring-3 mkdir marker time to
        # appear once preemption starts INIT running.
        got_marker = wait_for(
            lambda: serial_contains("[uitest] ring3 SYS_MKDIR /UITEST rc="), 60)
        time.sleep(0.5)  # flush
    finally:
        qemu.terminate()
        try:
            qemu.wait(timeout=5)
        except subprocess.TimeoutExpired:
            qemu.kill()

    with open(SERIAL_LOG, "r", errors="replace") as f:
        serial = f.read()

    ok = True

    # Layer A: INIT actually reached ring 3 and the syscall returned to it.
    if "INIT DONE" not in serial:
        return fail("INIT.ELF never reached ring 3 (no 'INIT DONE' marker) — the boot did "
                    "not get far enough to test the ring-3 path")
    if "[uitest] ring3 SYS_MKDIR /UITEST rc=0" not in serial:
        if "[uitest] ring3 SYS_MKDIR /UITEST rc!=0" in serial:
            return fail("ring-3 SYS_MKDIR returned NON-zero — the syscall/dispatch/capability "
                        "path for mkdir failed from userspace")
        return fail("no ring-3 SYS_MKDIR marker on serial (marker=%s)" % got_marker)
    print("[harness] Layer A: INIT issued SYS_MKDIR from ring 3 and it returned rc=0 "
          "(int 0x80 -> capability gate (CAP_FS_WRITE) -> vfs_mkdir)")

    # No capability denial for mkdir must appear (INIT holds CAP_ALL). A deny would be
    # audited as '[audit] deny ... sys=46'.
    if "sys=46" in serial and "[audit] deny" in serial:
        # only fail if a deny line specifically names sys=46
        for line in serial.splitlines():
            if "[audit] deny" in line and "sys=46" in line:
                ok = fail("mkdir was DENIED by the capability gate: %s" % line.strip()) == 0
                break

    # Layer B: /UITEST is a real directory on disk to an external FAT stack.
    if not mtools_dir_exists(FAT_IMG, "UITEST"):
        ok = fail("mtools does not see /UITEST as a directory after boot — the ring-3 mkdir "
                  "did not write real on-disk structure") == 0
    else:
        print("[harness] Layer B: mtools confirms /UITEST is a real on-disk directory "
              "(created by INIT from ring 3 this boot)")

    if ok:
        print("PASS: ring-3 SYS_MKDIR verified end-to-end in QEMU — a real ring-3 process "
              "created a directory through the syscall + capability path, confirmed on disk "
              "by an independent FAT stack")
        return 0
    return 1


if __name__ == "__main__":
    sys.exit(main())
