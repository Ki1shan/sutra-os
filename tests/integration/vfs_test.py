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
    """Extract ::/name (any depth, e.g. "VDIR/V.TXT") from the FAT image with mcopy
    (an external FAT stack). Returns the file bytes, or None if mcopy could not read
    it."""
    out = "/tmp/vx_" + name.replace(".", "_").replace("/", "_")
    _rm(out)
    r = subprocess.run(["mcopy", "-n", "-i", img, "::/" + name, out],
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if r.returncode != 0 or not os.path.exists(out):
        return None
    with open(out, "rb") as f:
        data = f.read()
    _rm(out)
    return data


def mtools_dir_exists(img, name):
    """True iff ::/name is a real directory to mtools (mdir succeeds on it). This is
    the independent, external-FAT-stack confirmation that mkdir created a genuine
    on-disk subdirectory, not just a serial line claiming success."""
    r = subprocess.run(["mdir", "-i", img, "::/" + name],
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    return r.returncode == 0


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

    # 4b. Phase A read-side subdirectory traversal: each subdir leaf, streamed by the
    #     cluster fat_resolve descended to, must digest to the independent formula.
    #     A wrong descent (wrong dir cluster, off-by-one component walk) yields a
    #     wrong digest here rather than a silent pass.
    for path, data in sorted(fatgen.SUBDIR_FILES.items()):
        vpath = "/" + path                      # kernel logs the absolute path
        want = djb2_64(data)
        pat = r"\[vfs\] subdir read %s \((\d+) bytes\) djb2=(0x[0-9a-f]{16})" % re.escape(vpath)
        m = re.search(pat, serial)
        if not m:
            ok = fail("no VFS subdir read line for %s on serial" % vpath) == 0
            continue
        got_len = int(m.group(1))
        got_digest = int(m.group(2), 16)
        if got_len != len(data):
            ok = fail("subdir %s length %d != %d" % (vpath, got_len, len(data))) == 0
        elif got_digest != want:
            ok = fail("subdir %s djb2 mismatch: vfs=0x%016x expected=0x%016x (the read "
                      "descended to the wrong bytes)" % (vpath, got_digest, want)) == 0
        else:
            print("[harness] VFS read %s djb2=0x%016x over %d bytes — matches formula "
                  "(subdir traversal returns correct leaf bytes)" % (vpath, got_digest, got_len))

    # 4b-lfn. VFAT LONG-name read through the real block path: each mtools-authored
    #     long-named root file, opened BY ITS LONG NAME and streamed, must digest to
    #     the independent formula. mtools wrote the LFN slots; the kernel's fat_lfn_*
    #     reassembly recovered the name and fat_resolve matched it — a broken read
    #     yields a wrong digest (or a missing line), never a silent pass.
    for path, data in sorted(fatgen.LONGNAME_FILES.items()):
        vpath = "/" + path
        want = djb2_64(data)
        pat = r"\[vfs\] longname read %s \((\d+) bytes\) djb2=(0x[0-9a-f]{16})" % re.escape(vpath)
        m = re.search(pat, serial)
        if not m:
            ok = fail("no VFS longname read line for %s on serial" % vpath) == 0
            continue
        got_len = int(m.group(1))
        got_digest = int(m.group(2), 16)
        if got_len != len(data):
            ok = fail("longname %s length %d != %d" % (vpath, got_len, len(data))) == 0
        elif got_digest != want:
            ok = fail("longname %s djb2 mismatch: vfs=0x%016x expected=0x%016x (LFN "
                      "reassembly recovered the wrong file)" % (vpath, got_digest, want)) == 0
        else:
            print("[harness] VFS read %s djb2=0x%016x over %d bytes — matches formula "
                  "(LFN long name reassembled + resolved through block path)"
                  % (vpath, got_digest, got_len))

    # 4c. vfs_list descends a subdirectory: /DOCS holds README.TXT + NOTES/ = 2 entries
    #     (a file and a nested directory). A flat-root-only lister would report a
    #     negative rc (ENOTDIR) instead of a count.
    m = re.search(r"\[vfs\] list /DOCS -> (\d+) entries", serial)
    if not m:
        ok = fail("no '[vfs] list /DOCS -> N entries' line on serial (subdir listing "
                  "failed or returned an error rc)") == 0
    elif int(m.group(1)) != 2:
        ok = fail("list /DOCS reported %s entries, expected 2 (README.TXT + NOTES/)"
                  % m.group(1)) == 0
    else:
        print("[harness] vfs_list /DOCS -> 2 entries (README.TXT + NOTES/) — listing "
              "descended the subdirectory chain, not the flat root")

    # 4d. Phase B write-into-subdirectory + mkdir (fat_mkdir_path / fat_create_file_path,
    #     step 5 of the self-test). mkdir /WORK, create /WORK/HELLO.TXT (1500 bytes,
    #     formula (i*29+5)&0xFF), read it back through the Phase A read path. The
    #     digest is recomputed here independently; a wrong dir placement or a wrong
    #     write yields a wrong digest, never a silent pass.
    work_bytes = bytes((i * 29 + 5) & 0xFF for i in range(1500))
    if "[vfs] mkdir /WORK: rc=0" not in serial:
        ok = fail("mkdir /WORK did not report rc=0 (Phase B create-dir failed)") == 0
    else:
        print("[harness] mkdir /WORK rc=0")
    m = re.search(r"\[vfs\] subdir write\+read /WORK/HELLO\.TXT \((\d+) bytes\) djb2=(0x[0-9a-f]{16})", serial)
    if not m:
        ok = fail("no /WORK/HELLO.TXT write+read djb2 line on serial") == 0
    else:
        got_len, got_digest = int(m.group(1)), int(m.group(2), 16)
        if got_len != 1500 or got_digest != djb2_64(work_bytes):
            ok = fail("/WORK/HELLO.TXT mismatch: len=%d digest=0x%016x (want 1500 / 0x%016x)"
                      % (got_len, got_digest, djb2_64(work_bytes))) == 0
        else:
            print("[harness] /WORK/HELLO.TXT write+read djb2=0x%016x over 1500 bytes — matches "
                  "formula (Phase B write-into-subdir correct)" % got_digest)

    # 4e. vfs_mkdir wrapper (the kernel entry the ring-3 SYS_MKDIR calls): /VDIR made,
    #     lists empty, then a file created into it reads back to its independent digest.
    vdir_bytes = bytes((i * 13 + 7) & 0xFF for i in range(700))
    if "[vfs] vfs_mkdir /VDIR: rc=0" not in serial:
        ok = fail("vfs_mkdir /VDIR did not report rc=0") == 0
    else:
        print("[harness] vfs_mkdir /VDIR rc=0")
    if "[vfs] list /VDIR (fresh, empty) -> 0 entries" not in serial:
        ok = fail("fresh /VDIR did not list as 0 entries (a real empty dir skips ./..)") == 0
    m = re.search(r"\[vfs\] vfs_mkdir dir usable: /VDIR/V\.TXT \((\d+) bytes\) djb2=(0x[0-9a-f]{16})", serial)
    if not m:
        ok = fail("no /VDIR/V.TXT usable-dir djb2 line on serial") == 0
    else:
        got_len, got_digest = int(m.group(1)), int(m.group(2), 16)
        if got_len != 700 or got_digest != djb2_64(vdir_bytes):
            ok = fail("/VDIR/V.TXT mismatch: len=%d digest=0x%016x (want 700 / 0x%016x)"
                      % (got_len, got_digest, djb2_64(vdir_bytes))) == 0
        else:
            print("[harness] /VDIR/V.TXT via vfs_mkdir'd dir djb2=0x%016x over 700 bytes — the "
                  "wrapper made a real, usable directory" % got_digest)

    # 4f. Subdir in-place REPLACE (the last real FS gap, now closed): /VDIR/EDIT.TXT
    #     is created @400B then re-opened WRONLY|O_REPLACE with a different formula @900B
    #     (fat_replace_file_path). The kernel digests the read-back; we recompute the
    #     E2 formula independently, so a replace that kept old bytes, mis-sized, or hit
    #     the wrong dir yields a wrong digest here, never a silent pass. mtools confirms
    #     the on-disk bytes below (Layer B).
    edit_bytes = bytes((i * 23 + 1) & 0xFF for i in range(900))
    m = re.search(r"\[vfs\] subdir in-place REPLACE proven: /VDIR/EDIT\.TXT 400->(\d+) bytes djb2=(0x[0-9a-f]{16})", serial)
    if not m:
        ok = fail("no subdir in-place REPLACE proof line for /VDIR/EDIT.TXT on serial "
                  "(subdir O_REPLACE did not commit through fat_replace_file_path)") == 0
    else:
        got_len, got_digest = int(m.group(1)), int(m.group(2), 16)
        if got_len != 900 or got_digest != djb2_64(edit_bytes):
            ok = fail("/VDIR/EDIT.TXT replace mismatch: len=%d digest=0x%016x (want 900 / 0x%016x)"
                      % (got_len, got_digest, djb2_64(edit_bytes))) == 0
        else:
            print("[harness] /VDIR/EDIT.TXT in-place REPLACE 400->900 bytes djb2=0x%016x — a file "
                  "inside a folder was overwritten (fs.edit/fs.append now work in subdirs)" % got_digest)

    # 4g. VFAT LONG-name WRITE in root (Fix 2 phase 2c/2e-write): package2.json has a
    #     4-char extension, so vfs_open(WRONLY|CREAT) must drive fat_create_at's LFN
    #     branch (alias + LFN slots + short commit). The kernel re-opens BY THE LONG
    #     NAME and digests it; we recompute the formula independently, so a broken
    #     alias/checksum or a short-entry-only write fails read-by-long-name or the
    #     digest, never a silent pass. mtools confirms the real LFN slots below (Layer B).
    pkg2_bytes = bytes((i * 19 + 3) & 0xFF for i in range(1234))
    m = re.search(r"\[vfs\] root long-name WRITE proven: package2\.json \((\d+) bytes\) djb2=(0x[0-9a-f]{16})", serial)
    if not m:
        ok = fail("no root long-name WRITE proof line for package2.json on serial "
                  "(LFN write did not commit, or read-by-long-name failed)") == 0
    else:
        got_len, got_digest = int(m.group(1)), int(m.group(2), 16)
        if got_len != 1234 or got_digest != djb2_64(pkg2_bytes):
            ok = fail("package2.json long-name write mismatch: len=%d digest=0x%016x (want 1234 / 0x%016x)"
                      % (got_len, got_digest, djb2_64(pkg2_bytes))) == 0
        else:
            print("[harness] root long-name WRITE package2.json 1234 bytes djb2=0x%016x — the AI can "
                  "create files with any extension / >8-char names (VFAT LFN write)" % got_digest)

    # 4h. VFAT LONG-name mkdir (Fix 2): /LongProject.dir has an 11-char base, so
    #     vfs_mkdir must drive fat_mkdir_at's LFN branch. A listable result proves a
    #     real directory; mtools confirms it by long name below (Layer B).
    if "[vfs] long-name mkdir proven: /LongProject.dir listable" not in serial:
        ok = fail("no long-name mkdir proof line for /LongProject.dir on serial "
                  "(fat_mkdir_at LFN branch did not create a listable long-named dir)") == 0
    else:
        print("[harness] long-name mkdir /LongProject.dir listable — directories get VFAT long names too")

    # NOTE: the ring-3 SYS_MKDIR /UITEST proof is deliberately NOT here. This harness
    # stops at "[kbd] READY", which prints BEFORE INIT.ELF is spawned (kernel_main.c),
    # so INIT never runs in this window — the sc==2 fault check below confirms no
    # user syscalls occur. The ring-3 path (int 0x80 -> cap gate -> vfs_mkdir) is
    # proven by a separate full-boot capture; see mkdir_ring3_test.py.

    # 11. Phase 2d: subdir directory growth + cluster-spanning LFN write. /BIG holds
    #     18 short files + one 183-char long name (17 slots > one 16-slot cluster, so
    #     its LFN run spans a grown cluster). The kernel prints an independent djb2 the
    #     harness recomputes from the byte formula; the entry count must be 19.
    big_name = "".join(chr(ord("A") + (i % 26)) for i in range(180)) + ".TS"
    big_bytes = bytes(((i * 7 + 11) & 0xFF) for i in range(650))
    want_big = djb2_64(big_bytes)
    m = re.search(r"\[vfs\] 2d subdir GROWTH proven: /BIG (\d+) entries incl "
                  r"183-char spanning name \((\d+) bytes\) djb2=(0x[0-9a-f]{16})", serial)
    if not m:
        ok = fail("no 2d subdir-growth proof line on serial (dir growth / cluster-spanning "
                  "LFN write did not complete — subdirs still capped at one cluster)") == 0
    else:
        n_ent, blen, bdig = int(m.group(1)), int(m.group(2)), int(m.group(3), 16)
        if n_ent != 19:
            ok = fail("2d /BIG has %d entries, expected 19 (18 short + 1 long)" % n_ent) == 0
        elif blen != 650 or bdig != want_big:
            ok = fail("2d spanning long-name djb2 mismatch: vfs=0x%016x expected=0x%016x "
                      "(len %d) — the cluster-spanning LFN write did not round-trip"
                      % (bdig, want_big, blen)) == 0
        else:
            print("[harness] 2d subdir grew to hold 19 entries incl a 183-char cluster-spanning "
                  "long name; read-back djb2=0x%016x matches the formula over 650 bytes" % bdig)

    # 4g. Phase 1 delete + rename: the kernel drove create -> rename (relink, no
    #     copy) -> read-back BY THE NEW NAME -> unlink -> gone, and refused to
    #     unlink a protected system ELF (EPERM). Layer B below confirms externally
    #     that /DEL2.TXT is really absent on disk to mtools, not just to the kernel.
    if "[vfs] del: create->rename->readback->unlink->gone proven" not in serial:
        ok = fail("no del: create->rename->readback->unlink->gone proof line on serial "
                  "(SYS_UNLINK/SYS_RENAME kernel path failed)") == 0
    else:
        print("[harness] kernel proved create->rename->readback->unlink->gone (SYS_RENAME + SYS_UNLINK)")
    if "[vfs] del: protected-file unlink refused (EPERM) — guard holds" not in serial:
        ok = fail("no protected-file unlink EPERM guard line on serial — unlink() may not "
                  "enforce the KERNEL/INIT/AI_SVC write guard") == 0
    else:
        print("[harness] kernel refused to unlink a protected system ELF (EPERM) — write guard holds for delete")

    # 4c. Phase 2: the Recycle-Bin protocol end-to-end (delete -> list under /BIN ->
    #     restore to the original path -> delete again -> empty/unlink -> gone). This is
    #     the exact SYS_RENAME/SYS_UNLINK sequence user/recycle_bin.c marshals from ring 3.
    if "[vfs] bin: delete->list->restore->delete->empty->gone proven" not in serial:
        ok = fail("no Recycle-Bin protocol proof line on serial "
                  "(delete/list/restore/empty over /BIN failed)") == 0
    else:
        print("[harness] kernel proved the Recycle-Bin protocol: delete->list->restore->delete->empty->gone")

    # 4d. Phase 4 large-file STREAMING: /HUGE.DAT is 262144 bytes, past the 8192-byte
    #     whole-file staging buffer (so the write MUST stream) and 512 clusters on this
    #     512-byte-cluster image (past the old 64-cluster create cap). The kernel prints
    #     an independent djb2 we recompute from the byte formula, plus fat_statfs free
    #     space before create / after create / after unlink: create must consume >= the
    #     file size and unlink must return free space to its pre-create value.
    HLEN = 262144
    huge_bytes = bytes(((i * 7 + 11) & 0xFF) for i in range(HLEN))
    want_huge = djb2_64(huge_bytes)
    m = re.search(r"\[vfs\] huge: stream-write \((\d+) bytes\) djb2=(0x[0-9a-f]{16}) "
                  r"free_before=(\d+) free_after_create=(\d+) free_after_unlink=(\d+)", serial)
    if not m:
        ok = fail("no large-file streaming proof line on serial (fat_stream_* write path "
                  "did not round-trip a 256 KB file)") == 0
    else:
        hlen, hdig = int(m.group(1)), int(m.group(2), 16)
        f0, f1, f2 = int(m.group(3)), int(m.group(4)), int(m.group(5))
        if hlen != HLEN or hdig != want_huge:
            ok = fail("large-file streaming djb2 mismatch: vfs=0x%016x expected=0x%016x (len %d) "
                      "— the streaming write did not round-trip" % (hdig, want_huge, hlen)) == 0
        elif f1 + HLEN > f0:
            ok = fail("large-file create freed too little: free_before=%d free_after_create=%d "
                      "(must consume >= %d bytes)" % (f0, f1, HLEN)) == 0
        elif f2 != f0:
            ok = fail("large-file unlink did not reclaim clusters: free_before=%d "
                      "free_after_unlink=%d" % (f0, f2)) == 0
        else:
            print("[harness] large-file streaming: 256 KB (512 clusters, past the 64-cluster cap) "
                  "written via fat_stream_*, read-back djb2=0x%016x matches the formula, and "
                  "unlink reclaimed every cluster (free %d -> %d -> %d)" % (hdig, f0, f1, f2))

    # 4e. Phase 4 large in-place REPLACE. /HREP.DAT is created at 200000 bytes then
    #     REPLACEd (VFS_O_REPLACE) with a DIFFERENT, smaller 98304-byte payload — both far
    #     past the 8192 staging buffer, so the replace must stream to a temp and swap in.
    #     Prove: the replace succeeds (no error), reads back byte-identical to the NEW
    #     content, and the old chain is freed (free space rises across the smaller replace).
    RB = 98304
    rep_bytes = bytes(((i * 13 + 5) & 0xFF) for i in range(RB))
    want_rep = djb2_64(rep_bytes)
    m = re.search(r"\[vfs\] hrep: replace \((\d+) bytes\) djb2=(0x[0-9a-f]{16}) "
                  r"free_afterA=(\d+) free_afterB=(\d+) free_final=(\d+)", serial)
    if not m:
        ok = fail("no large in-place REPLACE proof line on serial (streaming replace did not "
                  "round-trip / it errored instead of succeeding)") == 0
    else:
        rlen, rdig = int(m.group(1)), int(m.group(2), 16)
        fa, fb, ff = int(m.group(3)), int(m.group(4)), int(m.group(5))
        if rlen != RB or rdig != want_rep:
            ok = fail("large REPLACE djb2 mismatch: vfs=0x%016x expected=0x%016x (len %d) — the "
                      "in-place replace did not round-trip the new content" % (rdig, want_rep, rlen)) == 0
        elif not (fb > fa):
            ok = fail("large REPLACE leaked the old chain: free_afterA=%d free_afterB=%d (a smaller "
                      "replacement must FREE space, not consume more)" % (fa, fb)) == 0
        else:
            print("[harness] large in-place REPLACE: 200 KB file overwritten in place with 96 KB of "
                  "different content (both streamed), read-back djb2=0x%016x matches, old chain freed "
                  "(free %d -> %d), no error surfaced" % (rdig, fa, fb))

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

    # Phase B, independent on-disk confirmation: /WORK and /VDIR are REAL directories
    # to mtools, and the files created inside them extract byte-for-byte. This is the
    # external-FAT-stack proof that mkdir + write-into-subdir wrote genuine on-disk
    # structure, not just serial lines claiming success.
    if not mtools_dir_exists(FAT_IMG, "WORK"):
        ok = fail("mtools does not see /WORK as a directory — mkdir did not create real "
                  "on-disk structure") == 0
    else:
        print("[harness] mtools confirms /WORK is a real on-disk directory")
    got = mtools_read(FAT_IMG, "WORK/HELLO.TXT")
    if got is None or got != work_bytes:
        ok = fail("mtools could not extract /WORK/HELLO.TXT byte-identical to the formula "
                  "(got %s)" % ("None" if got is None else "%d bytes" % len(got))) == 0
    else:
        print("[harness] mtools extracted /WORK/HELLO.TXT (%d bytes) — byte-identical to formula"
              % len(got))

    if not mtools_dir_exists(FAT_IMG, "VDIR"):
        ok = fail("mtools does not see /VDIR as a directory — vfs_mkdir did not create real "
                  "on-disk structure") == 0
    else:
        print("[harness] mtools confirms /VDIR is a real on-disk directory")
    got = mtools_read(FAT_IMG, "VDIR/V.TXT")
    if got is None or got != vdir_bytes:
        ok = fail("mtools could not extract /VDIR/V.TXT byte-identical to the formula "
                  "(got %s)" % ("None" if got is None else "%d bytes" % len(got))) == 0
    else:
        print("[harness] mtools extracted /VDIR/V.TXT (%d bytes) — byte-identical to formula"
              % len(got))
    got = mtools_read(FAT_IMG, "VDIR/EDIT.TXT")
    if got is None or got != edit_bytes:
        ok = fail("mtools could not extract /VDIR/EDIT.TXT byte-identical to the E2 formula "
                  "(subdir in-place REPLACE did not land the new 900 bytes on disk; got %s)"
                  % ("None" if got is None else "%d bytes" % len(got))) == 0
    else:
        print("[harness] mtools extracted /VDIR/EDIT.TXT (%d bytes) — the overwritten bytes are "
              "real on-disk FAT to an external stack, not just a serial claim" % len(got))

    # mtools resolves package2.json ONLY by its VFAT long name (its 8.3 alias is
    # NAME~1-style, not "package2.json"), so a successful mcopy proves the kernel
    # wrote real, checksum-valid LFN slots that an external FAT stack accepts.
    got = mtools_read(FAT_IMG, "package2.json")
    if got is None or got != pkg2_bytes:
        ok = fail("mtools could not extract package2.json by its long name (the kernel's LFN "
                  "write slots/checksum are not valid to an external FAT stack; got %s)"
                  % ("None" if got is None else "%d bytes" % len(got))) == 0
    else:
        print("[harness] mtools extracted package2.json (%d bytes) by long name — the kernel's "
              "VFAT LFN write is real on disk, not just a serial claim" % len(got))

    # mtools resolves /LongProject.dir only by its long name → a real, LFN-slotted dir.
    if not mtools_dir_exists(FAT_IMG, "LongProject.dir"):
        ok = fail("mtools does not see /LongProject.dir as a directory by its long name "
                  "(fat_mkdir_at LFN write did not land valid slots)") == 0
    else:
        print("[harness] mtools confirms /LongProject.dir is a real on-disk directory by long name")

    # 2d Layer B: /BIG is a real grown directory to mtools, and the 183-char long
    # name resolves ONLY by its VFAT long name across the cluster boundary, extracting
    # byte-for-byte. This is the external-stack proof that dir growth + spanning LFN
    # slots are genuine on-disk FAT, not just a serial claim.
    if not mtools_dir_exists(FAT_IMG, "BIG"):
        ok = fail("mtools does not see /BIG as a directory — 2d dir growth did not create "
                  "real on-disk structure") == 0
    else:
        print("[harness] mtools confirms /BIG is a real on-disk directory")
    got = mtools_read(FAT_IMG, "BIG/" + big_name)
    if got is None or got != big_bytes:
        ok = fail("mtools could not extract /BIG/<183-char> by its long name across the grown "
                  "cluster (spanning LFN slots/checksum invalid to an external FAT stack; got %s)"
                  % ("None" if got is None else "%d bytes" % len(got))) == 0
    else:
        print("[harness] mtools extracted the 183-char /BIG file by long name (%d bytes) — the "
              "cluster-spanning LFN write is real on disk to an external FAT stack" % len(got))

    # Phase 1 delete Layer B: the unlinked file must be GONE to an external FAT
    # stack — mcopy must NOT be able to extract /DEL2.TXT (nor the pre-rename
    # /DEL.TXT). This is the non-fakeable external proof that SYS_UNLINK really
    # freed the entry on disk, not just hid it from the kernel's own reader.
    if mtools_read(FAT_IMG, "DEL2.TXT") is not None:
        ok = fail("mtools STILL extracts /DEL2.TXT after unlink — the delete did not remove "
                  "the entry on disk (only the kernel's own reader was fooled)") == 0
    elif mtools_read(FAT_IMG, "DEL.TXT") is not None:
        ok = fail("mtools STILL extracts the pre-rename /DEL.TXT — rename left the old entry "
                  "on disk (it copied instead of relinking)") == 0
    else:
        print("[harness] mtools confirms /DEL2.TXT and /DEL.TXT are both absent on disk — "
              "SYS_UNLINK/SYS_RENAME really removed/relinked the entry to an external FAT stack")

    if ok:
        print("PASS: minimal VFS verified end-to-end in QEMU — mount, streaming read, "
              "create-through-close, in-boot read-back AND independent post-run mtools "
              "cross-check, pre-existing files preserved")
        return 0
    return 1


if __name__ == "__main__":
    sys.exit(main())
