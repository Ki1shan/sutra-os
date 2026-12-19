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

Usage:  python3 tests/integration/make_fat_image.py <out.img> [size_mib] [--scratch] [--model]
Requires: mtools (mformat, mcopy) on PATH.
"""

import subprocess
import sys
import os

# ---- Combined-bootable (M6) partition layout --------------------------------
# The release appliance is ONE MBR-partitioned disk: LBA0 holds a real MBR
# (Limine boot code + partition table), and the FAT16 the kernel mounts lives
# INSIDE partition 1, starting at 1 MiB (sector 2048 — the conventional
# alignment, and past the MBR-gap Limine needs for its stage2). Limine's
# bios-install requires an MBR device and would clobber a BPB placed at LBA0, so
# the FAT can NOT sit at LBA0 (see kernel/fs/mbr.h). All mtools commands then
# operate on `img@@1M` so they read/write the partition's FAT, not LBA0.
#
# For every non-bootable image these stay 0/None, so mtools targets the bare
# file exactly as before — existing fixtures are byte-identical (zero regression).
_PART_OFFSET_MIB = 0        # 1 when authoring a partitioned bootable disk
_MIMG = None                # "<out>@@1M" when partitioned, else None


def mimg(out):
    """The mtools image spec: the partition (`out@@1M`) when authoring a
    combined bootable disk, else the bare file. Every mformat/mcopy/mmd goes
    through this so one flag switches the whole authoring into the partition."""
    return _MIMG if _MIMG else out


# ---- G-D read fixture content (the contract; duplicated in test_fat.c) ----
HELLO_NAME = "HELLO.TXT"
HELLO_TEXT = b"Hello from Buddy OS G-D FAT16 reader!\n"   # 38 bytes, one cluster

MAGIC_NAME = "MAGIC.BIN"
MAGIC_DATA = b"BUDDYFAT"                                   # 8 bytes

BIG_NAME = "BIG.DAT"
BIG_LEN  = 10000                                           # forces a multi-cluster chain
BIG64_NAME = "BIG64.DAT"
BIG64_LEN  = 200000                                        # 4 clusters at 64 KB (3 full + partial)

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

# ---- Phase A read-side subdirectory fixture (the contract; mirrored in tests) ----
# Real FAT16 directory clusters authored by mtools' `mmd`. The kernel's read-side
# traversal (fat_resolve/fat_dir_list) must descend into these and read the leaf
# files by cluster, exactly like a root file. Keys are "DIR/NAME.EXT" (8.3 per
# level); test_vfs.c and the QEMU Files-app proof recompute these byte-for-byte.
SUBDIR_FILES = {
    "DOCS/README.TXT":     b"Buddy OS subdirectory read test.\n",     # /DOCS
    "DOCS/NOTES/A.TXT":    b"nested two levels deep\n",               # /DOCS/NOTES
}

# ---- VFAT long-name (LFN) read fixture (the contract; mirrored in test_fat.c) ----
# Real long names authored by mtools' mcopy, which writes genuine VFAT LFN slots
# (attr 0x0F, UCS-2, last-to-first) + a hidden 8.3 alias keyed by checksum. The
# kernel's LFN reassembly (fat_lfn_* in fat.h) must recover these EXACT names on
# read. Each of the three needs LFN (4-char ext / mixed case), so an 8.3-only
# reader could not see them — proving reassembly, not luck. Root-level: the
# fixed-size root dir already fits a 21-slot run, so no directory growth is needed
# to prove READ (growth is the subdir write case, phase 2d).
LONGNAME_FILES = {
    "index.html":   b"<!doctype html><title>SUTRA</title>\n",
    "package.json": b'{"name":"sutra","version":"0.8.0"}\n',
    "Main.java":    b"class Main { public static void main(String[] a){} }\n",
}


def std_folder_seeds():
    """The desktop Files app's sidebar (Home/Desktop/Downloads/Documents/Pictures/
    Videos) maps each entry to a REAL FAT16 folder. Author those folders so a click
    lists genuine on-disk contents. Each is seeded with one honest file (mmd only
    creates a dir that has a file under it), and the Pictures section is seeded with
    REAL image files in two locations so the type-aware photo aggregate has actual
    photos to collect — proving "photos go to the photos section" across folders."""
    seeds = {
        "HOME/Desktop/Welcome.txt":  b"Welcome to SUTRA OS.\n",
        "HOME/Documents/Readme.txt": b"Your documents live here.\n",
        "HOME/Downloads/Readme.txt": b"Downloaded files land here.\n",
        "HOME/Pictures/Readme.txt":  b"Your pictures live here.\n",
        "HOME/Videos/Readme.txt":    b"Your videos live here.\n",
        "HOME/Music/Readme.txt":     b"Your music lives here.\n",
    }
    # Real photos: a genuine PNG dropped into two folders. The Pictures view scans
    # root + every standard folder and collects image-extension files, so both show.
    for src in ("user/logo_s.png",):
        if os.path.isfile(src):
            data = open(src, "rb").read()
            seeds["HOME/Pictures/Logo.png"] = data     # a real photo in Pictures
            seeds["HOME/Desktop/Logo.png"]  = data     # a real photo elsewhere -> still shows in Pictures
            break
    return seeds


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


def _author(out_path, size_mib, files, dirs=None, cluster_sectors=None):
    """Zero-fill a fresh image, mformat it FAT16, mcopy `files` (a dict of
    name->bytes) into the root, and — when `dirs` is given — `mmd` each real
    subdirectory (a dict of "DIR/NAME.EXT"->bytes) and mcopy its files into it.
    Real FAT16 directory clusters, so the kernel's read-side traversal (Phase A)
    walks a genuine, mtools-authored folder tree. Returns `files`.

    `cluster_sectors` (Phase 4): sectors-per-cluster. None keeps mtools' default
    (1-sector clusters — the small fixtures). 64 → 32 KB clusters, which is what
    lets a FAT16 volume grow past ~32 MB to hold tens-of-MB files. The kernel
    reads sectors_per_cluster from the BPB dynamically, so a bigger cluster is
    ZERO kernel change; g_data_run in fat.c is sized for exactly one 32 KB cluster.
    ponytail: 32 KB clusters (-c 64) waste up to ~32 KB per small file and cap
    FAT16 near ~2 GB — fine for a dev OS; bump to -c 128 (and grow g_data_run) if
    a single volume ever needs >2 GB."""
    import os

    with open(out_path, "wb") as f:
        f.truncate((size_mib + _PART_OFFSET_MIB) * 1024 * 1024)

    # mformat with no -F picks FAT12/16 by cluster count; at >= a few MiB with the
    # default 1-sector clusters that is FAT16 (asserted by the consumers). With
    # -c 64 (32 KB clusters) the volume must be >~133 MB to stay in FAT16 range
    # (cluster count 4085..65524); the caller sizes it accordingly.
    fmt = ["mformat", "-i", mimg(out_path), "-v", "BUDDYFS16"]
    if cluster_sectors:
        fmt += ["-c", str(cluster_sectors)]
    subprocess.run(fmt, check=True)

    tmp = out_path + ".d"
    os.makedirs(tmp, exist_ok=True)
    for name, data in files.items():
        p = os.path.join(tmp, name)
        with open(p, "wb") as f:
            f.write(data)
        subprocess.run(["mcopy", "-i", mimg(out_path), p, "::/" + name], check=True)
        os.unlink(p)

    # Real subdirectories. `mmd` each unique directory prefix once (parents first),
    # then mcopy each file into "::/DIR/NAME". Paths use '/' and are 8.3 per level.
    if dirs:
        made = set()
        for path in dirs:
            parts = path.split("/")
            for depth in range(1, len(parts)):
                d = "/".join(parts[:depth])
                if d and d not in made:
                    subprocess.run(["mmd", "-i", mimg(out_path), "::/" + d], check=True)
                    made.add(d)
        for path, data in dirs.items():
            p = os.path.join(tmp, "f.bin")
            with open(p, "wb") as f:
                f.write(data)
            subprocess.run(["mcopy", "-i", mimg(out_path), p, "::/" + path], check=True)
            os.unlink(p)

    os.rmdir(tmp)
    return files


def build_image(out_path, size_mib=16, cluster_sectors=None):
    """G-D read fixture: the three known files, no write marker. Plus the Phase A
    subdirectory tree so the host FAT/VFS mirror tests can walk real folders."""
    return _author(out_path, size_mib, {
        HELLO_NAME: HELLO_TEXT,
        MAGIC_NAME: MAGIC_DATA,
        BIG_NAME:   big_bytes(),
        **LONGNAME_FILES,
    }, dirs=SUBDIR_FILES, cluster_sectors=cluster_sectors)


def big64_bytes():
    """BIG64.DAT content: byte[i] = (i*29 + 5) & 0xFF. BIG64_LEN spans four
    64 KB clusters (three full + one partial), so a correct read-back proves
    cluster-chain following AND partial-cluster reads at the Phase 4
    'bigger disk' cluster size (-c 128)."""
    return bytes((i * 29 + 5) & 0xFF for i in range(BIG64_LEN))


def build_fat64_image(out_path, size_mib=300):
    """Phase 4 'bigger disk' read fixture: 64 KB clusters (mformat -c 128),
    one multi-cluster file. 300 MiB keeps the volume in the FAT16 band
    (4085..65524 clusters -> ~254..~3906 MiB at 64 KB clusters). Consumed by
    tests/kernel/test_fat64.c with the pure parsers only — like test_fat.c,
    the block_read mechanism is proven in QEMU, not here."""
    return _author(out_path, size_mib, {
        BIG64_NAME: big64_bytes(),
    }, cluster_sectors=128)


def build_scratch_image(out_path, size_mib=16, cluster_sectors=None):
    """G-E write fixture: the SCRATCH.TAG authorization marker + a pre-existing
    KEEP.TXT. The kernel creates WHELLO.TXT/WROTE.DAT into the free space at boot.
    Also carries the Phase A subdirectory tree AND the desktop's standard folders
    (Desktop/Downloads/Documents/Pictures/Videos) with real photos in Pictures —
    this is the disk QEMU boots, so the Files app sidebar navigates genuine dirs."""
    dirs = dict(SUBDIR_FILES)
    dirs.update(std_folder_seeds())
    return _author(out_path, size_mib, {
        SCRATCH_TAG_NAME: SCRATCH_TAG_DATA,
        KEEP_NAME:        KEEP_DATA,
        **LONGNAME_FILES,
    }, dirs=dirs, cluster_sectors=cluster_sectors)


MODEL_FILES = (
    ("ai/model/model.safetensors", "MODEL.BF1"),
    ("ai/model/config.json", "CONFIG.JSN"),
    ("ai/model/tokenizer.json", "TOKENIZR.JSN"),
    ("ai/model/tokenizer_config.json", "TOKENCFG.JSN"),
    ("ai/model/generation_config.json", "GENCFG.JSN"),
    ("ai/model/chat_template.jinja", "CHAT.JINJ"),
    ("ai/model/MODEL_MANIFEST.json", "MANIFEST.JSN"),
)


def copy_model_package(out_path):
    """Copy the validated package using root-level 8.3 aliases.

    The kernel's production filesystem scope is a FAT16 root with short names.
    Keep the source package unchanged in the repository while giving the native
    userspace runtime stable names it can open through the existing VFS ABI.
    """
    import os

    copied = []
    for source, target in MODEL_FILES:
        if not os.path.isfile(source):
            raise FileNotFoundError(source)
        subprocess.run(["mcopy", "-i", mimg(out_path), source, "::/" + target], check=True)
        copied.append((target, os.path.getsize(source)))
    return copied


def copy_model_index(out_path):
    """Generate and install the compact tensor index alongside the package."""
    import os
    import tempfile

    fd, index_path = tempfile.mkstemp(prefix="sutra-model-", suffix=".idx")
    os.close(fd)
    try:
        subprocess.run([
            sys.executable, "scripts/build_model_index.py",
            "ai/model/model.safetensors", index_path,
        ], check=True)
        subprocess.run(["mcopy", "-i", mimg(out_path), index_path, "::/MODEL.IDX"], check=True)
        return [("MODEL.IDX", os.path.getsize(index_path))]
    finally:
        os.unlink(index_path)


def copy_tokenizer_tables(out_path):
    """Compile tokenizer.json into the guest SUTOK1 table (TOKENIZR.BIN).

    The guest loads this flat, bounds-checked binary instead of parsing the
    11 MB tokenizer.json — it is what makes text-in/text-out (real chat) work
    on the freestanding service."""
    import os
    import tempfile

    fd, table_path = tempfile.mkstemp(prefix="sutra-tok-", suffix=".bin")
    os.close(fd)
    try:
        subprocess.run([
            sys.executable, "scripts/build_tokenizer_tables.py",
            "ai/model/tokenizer.json", table_path,
        ], check=True)
        subprocess.run(["mcopy", "-i", mimg(out_path), table_path, "::/TOKENIZR.BIN"],
                       check=True)
        return [("TOKENIZR.BIN", os.path.getsize(table_path))]
    finally:
        os.unlink(table_path)


def make_bootable(out_path):
    """Turn a partitioned image into a BIOS-bootable combined disk (M6 appliance).

    Precondition: main() authored the FAT16 INSIDE partition 1 at 1 MiB (mtools
    `@@1M`), leaving LBA0 zeroed. This function copies the Limine boot files onto
    that SAME partition FAT (the kernel remounts it partition-relative at runtime,
    see kernel/fs/mbr.h), writes a real MBR partition table at LBA0 with `sfdisk`
    (one bootable FAT16-LBA partition, start sector 2048, filling the disk), then
    runs Limine's NORMAL `bios-install` (no `--force`) — which needs the MBR it now
    finds and installs boot code into the MBR + the sub-2048-sector gap, leaving
    the partition's BPB untouched. ONE disk boots AND serves the runtime FS, and
    the kernel's FAT journal (partition-relative sector 0 = the VBR) never collides
    with Limine's LBA0 boot code.
    """
    kernel_elf = "build/kernel.elf"
    limine_conf = "boot/limine/limine.conf"
    limine_sys = "boot/limine/vendor/limine-bios.sys"
    limine_bin = "boot/limine/vendor/limine"
    for p in (kernel_elf, limine_conf, limine_sys, limine_bin):
        if not os.path.exists(p):
            raise FileNotFoundError("%s (run `make iso CC=gcc LD=gcc` first)" % p)
    subprocess.run(["mmd", "-i", mimg(out_path), "::/boot"], check=True)
    subprocess.run(["mmd", "-i", mimg(out_path), "::/boot/limine"], check=True)
    subprocess.run(["mcopy", "-i", mimg(out_path), kernel_elf, "::/boot/kernel.elf"], check=True)
    subprocess.run(["mcopy", "-i", mimg(out_path), limine_conf, "::/boot/limine/limine.conf"], check=True)
    subprocess.run(["mcopy", "-i", mimg(out_path), limine_sys, "::/boot/limine/limine-bios.sys"], check=True)
    # Write the MBR partition table into the (zeroed) LBA0: one bootable FAT16-LBA
    # (type 0x0e) partition starting at sector 2048, extending to the end of the
    # disk. sfdisk touches only the MBR (sectors 0..2047 region) — never the FAT
    # BPB at the partition start — so the filesystem authored above is preserved.
    sfdisk_script = "label: dos\nstart=2048, type=0e, bootable\n"
    subprocess.run(["sfdisk", out_path], input=sfdisk_script,
                   text=True, check=True)
    # NORMAL install (no --force): Limine now finds a valid MBR partition table and
    # installs its boot code without clobbering the FAT BPB (unlike the superfloppy
    # --force path, which did an MBR install over LBA0 and destroyed the FS).
    subprocess.run([limine_bin, "bios-install", out_path], check=True)


def main(argv):
    if len(argv) < 2:
        print("usage: make_fat_image.py <out.img> [size_mib=16] [--scratch] [--qwen-fixture] [--ai-service-fixture] [--bootable] [--clusters=N]", file=sys.stderr)
        return 2
    scratch = "--scratch" in argv
    model = "--model" in argv
    qwen = "--qwen-fixture" in argv
    ai_service_fixture = "--ai-service-fixture" in argv
    bootable = "--bootable" in argv
    fat64 = "--fat64-fixture" in argv
    # --clusters=N: sectors-per-cluster passed to mformat -c (Phase 4). Only the
    # shipped/deployment disk uses it (32 KB clusters → tens-of-MB files); the
    # host fixtures and the vfs_test small-cluster image omit it and stay 1-sector.
    cluster_sectors = None
    for a in argv[1:]:
        if a.startswith("--clusters="):
            cluster_sectors = int(a.split("=", 1)[1])
    pos = [a for a in argv[1:] if not a.startswith("--")]
    out = pos[0]
    if cluster_sectors is not None:
        # FAT16 requires 4085..65524 clusters. With fixed 512-byte sectors the
        # data region dominates, so the feasible size window per cluster size is
        # computable up front: refuse a volume that mformat would render FAT12
        # (too small) or that cannot be FAT16 (too large) BEFORE authoring it.
        #   -c 64  (32 KB clusters): ~133 .. ~2040 MiB
        #   -c 128 (64 KB clusters): ~254 .. ~3906 MiB  (needs fat.c g_data_run
        #                             >= 64 KiB, true since Phase 4)
        bounds = {64: (133, 2040), 128: (254, 3906)}
        if cluster_sectors in bounds:
            lo, hi = bounds[cluster_sectors]
            size_guess = int(pos[1]) if len(pos) > 1 else (1536 if model else 16)
            if not lo <= size_guess <= hi:
                raise SystemExit(
                    "--clusters=%d with %d MiB falls outside the FAT16 "
                    "cluster-count range (need %d..%d MiB)"
                    % (cluster_sectors, size_guess, lo, hi))
        elif cluster_sectors not in (1, 2, 4, 8, 16, 32):
            raise SystemExit("unsupported --clusters=%d (use 1..64 or 128)"
                             % cluster_sectors)
    if ai_service_fixture and not qwen:
        raise SystemExit("--ai-service-fixture requires --qwen-fixture")
    # Combined bootable disk: author the whole FS inside partition 1 at 1 MiB, so
    # every mtools call below targets `out@@1M`. LBA0 stays zeroed until
    # make_bootable() writes the MBR + installs Limine (see mimg / make_bootable).
    if bootable:
        global _PART_OFFSET_MIB, _MIMG
        _PART_OFFSET_MIB = 1
        _MIMG = out + "@@1M"
    size = int(pos[1]) if len(pos) > 1 else (1536 if model else 16)
    if fat64:
        files = build_fat64_image(out, size if len(pos) > 1 else 300)
    elif scratch:
        files = build_scratch_image(out, size, cluster_sectors)
    else:
        files = build_image(out, size, cluster_sectors)
    if qwen:
        import json, struct
        header = json.dumps({
            "__metadata__": {"format": "pt"},
            "model.embed_tokens.weight": {"dtype": "BF16", "shape": [2],
                                          "data_offsets": [0, 4]},
            "lm_head.weight": {"dtype": "BF16", "shape": [2, 2],
                               "data_offsets": [4, 12]},
        }, separators=(",", ":")).encode()
        header += b" " * ((8 - ((8 + len(header)) % 8)) % 8)
        payload = struct.pack("<6H", 0x3f80, 0x4000, 0x3f80, 0, 0, 0x3f80)
        os.makedirs("build", exist_ok=True)
        fixture = os.path.join("build", "qwen_fixture.safetensors")
        with open(fixture, "wb") as f:
            f.write(struct.pack("<Q", len(header)))
            f.write(header)
            f.write(payload)
        subprocess.run(["mcopy", "-i", mimg(out), fixture, "::/QWENFIX.BF1"], check=True)
        init_fixture = "user/ai_init.elf" if ai_service_fixture else "user/ai_dump.elf"
        subprocess.run(["mcopy", "-i", mimg(out), init_fixture, "::/INIT.ELF"], check=True)
        files["QWENFIX.BF1"] = open(fixture, "rb").read()
        files["INIT.ELF"] = open(init_fixture, "rb").read()
        if ai_service_fixture:
            marker = b"LOCAL-FIXTURE-V1\n"
            marker_path = os.path.join("build", "ai_service_fixture.marker")
            with open(marker_path, "wb") as marker_file:
                marker_file.write(marker)
            subprocess.run(["mcopy", "-i", mimg(out), marker_path, "::/AI.LOC"], check=True)
            files["AI.LOC"] = marker

    # The approval secret is deployment input, not a repository fixture.  A
    # launcher may provide a 32-byte file or explicit hex for CI.  If neither is
    # present the image intentionally has no key and the guest service fails closed.
    key_path = os.environ.get("SUTRA_APPROVAL_KEY_FILE")
    key_hex = os.environ.get("SUTRA_APPROVAL_KEY_HEX")
    key = None
    if key_path:
        with open(key_path, "rb") as key_file:
            key = key_file.read()
    elif key_hex:
        try:
            key = bytes.fromhex(key_hex)
        except ValueError:
            raise SystemExit("SUTRA_APPROVAL_KEY_HEX is not valid hex")
    if key is not None:
        if len(key) != 32:
            raise SystemExit("approval key provisioning requires exactly 32 bytes")
        provisioned = out + ".provisioned-key"
        try:
            with open(provisioned, "wb") as key_file:
                key_file.write(key)
            subprocess.run(["mcopy", "-i", mimg(out), provisioned, "::/AI_KEY.BIN"], check=True)
        finally:
            try:
                os.remove(provisioned)
            except FileNotFoundError:
                pass
        files["AI_KEY.BIN"] = key

    init_source = None if qwen else "user/init.elf"
    if model and os.environ.get("SUTRA_MODEL_INIT_ELF"):
        init_source = os.environ["SUTRA_MODEL_INIT_ELF"]
        if not os.path.isfile(init_source):
            raise SystemExit("SUTRA_MODEL_INIT_ELF does not exist: %s" % init_source)
    if init_source and os.path.exists(init_source):
        subprocess.run(["mcopy", "-i", mimg(out), init_source, "::/INIT.ELF"], check=True)
        files["INIT.ELF"] = open(init_source, "rb").read()

    if os.path.exists("user/sutra_test.elf") and not model:
        subprocess.run(["mcopy", "-i", mimg(out), "user/sutra_test.elf", "::/SUTRA.ELF"], check=True)
        files["SUTRA.ELF"] = open("user/sutra_test.elf", "rb").read()
    if os.path.exists("user/child.elf") and not model:

        subprocess.run(["mcopy", "-i", mimg(out), "user/child.elf", "::/CHILD.ELF"], check=True)
        files["CHILD.ELF"] = open("user/child.elf", "rb").read()

    # DISPLAY.ELF: Phase 4.4 display-negotiation proof payload (spawned over the
    # AI bridge by tests/integration/display_modes_qemu_test.py; policy row
    # CAP_BASELINE | CAP_FB in capability.c). Freestanding, self-terminating.
    if os.path.exists("user/display_test.elf") and not model:
        subprocess.run(["mcopy", "-i", mimg(out), "user/display_test.elf", "::/DISPLAY.ELF"], check=True)
        files["DISPLAY.ELF"] = open("user/display_test.elf", "rb").read()

    # /APPS: the dynamic-launcher install dir. The desktop "Apps" drawer scans
    # this folder (sys_dir_list) and launches whatever real ELFs it finds via
    # tool_exec("/APPS/<NAME>"). Seed it with one genuine, self-terminating ELF
    # so the launcher has a real app to run (child.elf: prints to stdout, exit 42
    # — observable on serial). Phase 2 fetches SUTRA app packages into here over
    # the network; the launcher is unchanged, only the source of the ELF differs.
    if os.path.exists("user/child.elf") and not model:
        subprocess.run(["mmd", "-i", mimg(out), "::/APPS"], check=True)
        subprocess.run(["mcopy", "-i", mimg(out), "user/child.elf", "::/APPS/DEMO.ELF"], check=True)
        files["APPS/DEMO.ELF"] = open("user/child.elf", "rb").read()
        # NET.ELF: a REAL ring-3 HTTP client (user/net_test.c) — resolves example.com,
        # connects :80, sends a GET, prints the actual server bytes to stdout. Launched
        # from the Apps window; proves the userspace fetch path end-to-end (needs the
        # rtl8139 NIC attached: -netdev user,id=n0 -device rtl8139,netdev=n0).
        if os.path.exists("user/net_test.elf"):
            subprocess.run(["mcopy", "-i", mimg(out), "user/net_test.elf", "::/APPS/NET.ELF"], check=True)
            files["APPS/NET.ELF"] = open("user/net_test.elf", "rb").read()

    if os.path.exists("user/ai_init.elf"):
        subprocess.run(["mcopy", "-i", mimg(out), "user/ai_init.elf", "::/INITAI.ELF"], check=True)
        files["INITAI.ELF"] = open("user/ai_init.elf", "rb").read()
    if os.path.exists("user/ai_svc.elf"):
        subprocess.run(["mcopy", "-i", mimg(out), "user/ai_svc.elf", "::/AI_SVC.ELF"], check=True)
        files["AI_SVC.ELF"] = open("user/ai_svc.elf", "rb").read()
        
    if os.path.exists("user/run.elf"):
        subprocess.run(["mcopy", "-i", mimg(out), "user/run.elf", "::/RUN.ELF"], check=True)
        files["RUN.ELF"] = open("user/run.elf", "rb").read()
        
    if os.path.exists("user/wget.elf"):
        subprocess.run(["mcopy", "-i", mimg(out), "user/wget.elf", "::/WGET.ELF"], check=True)
        files["WGET.ELF"] = open("user/wget.elf", "rb").read()

    model_files = copy_model_package(out) if model else []
    if model:
        model_files.extend(copy_model_index(out))
        model_files.extend(copy_tokenizer_tables(out))

    # Combined bootable disk (M6 release appliance): make LBA0 boot Limine, which
    # then loads /boot/kernel.elf off THIS SAME FAT16 the kernel remounts at runtime.
    # Done last so the boot files land in whatever free space remains.
    if bootable:
        make_bootable(out)

    kind = "scratch/write" if scratch else "read"
    if model:
        kind += "+model"
    if qwen:
        kind += "+qwen-fixture"
    if ai_service_fixture:
        kind += "+ai-service-local"
    if bootable:
        kind += "+bootable"
    print("authored FAT16 %s image %s (%d MiB) with:" % (kind, out, size))
    for name, data in files.items():
        print("  %-12s %6d bytes" % (name, len(data)))
    for name, length in model_files:
        print("  %-12s %12d bytes" % (name, length))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
