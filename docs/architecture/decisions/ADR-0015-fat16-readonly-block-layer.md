# ADR-0015: FAT16 Read-Only Filesystem + Block-Device Seam (v0.5 G-D)

## Status
Implemented, host-verified (**27 new checks in `test_block` + 30 in `test_fat`;
15 suites, 414 checks, 0 failures total**), and **VERIFIED IN REAL QEMU
(2026-08-26): a real FAT16 volume authored by `mtools` (`mformat`/`mcopy`) and
attached as the primary-master IDE disk was mounted (FAT16, 512 B/sector,
1 sector/cluster, 32481 clusters), its root directory listed (the three known
files with their exact sizes), `HELLO.TXT` echoed byte-for-byte, and the
multi-cluster `BIG.DAT` (10000 bytes, ~20 clusters) read back and reduced to a
djb2 digest that an out-of-band host check recomputed identically
(`0xb38b56e48add367d`).** See "Real QEMU evidence" and "Verification status" for
the exact evidence and its boundary (QEMU/TCG confirmed; FAT12/FAT32-reject,
subdirectories, LFN, and write still UNVERIFIED — write is G-E).

## Context
G-C (ADR-0014) can move sectors on and off a real disk. G-D needs a *filesystem*
on top of that: parse a volume, list a directory, and read a named file's bytes.
Two orthogonal decisions:

1. **How does the filesystem reach the disk?** If FAT called `ata_read_sectors`
   directly it would weld the filesystem to one specific controller, violating
   rule 6 (preserve modular architecture) and blocking the DMA/AHCI backend
   ADR-0014 explicitly kept the door open for.
2. **Which filesystem?** The space is wide: FAT12/16/32, ext2, ISO9660, or a
   bespoke format. A development-first OS at this stage needs a filesystem that is
   (a) small enough to read correctly in the masked boot window, (b) authorable
   and cross-checkable by *independent* host tooling so the tests are non-vacuous
   (rule 3), and (c) ubiquitous enough to interoperate with the outside world.

The same two constraints from G-C still hold: the only runtime window G-D can use
is the interrupts-masked boot window, and the driver underneath is fully polled.

## Decision

### 1. A thin block-device seam (`kernel/fs/block.h`), rule 6
Introduce `struct block_device { read; write; sector_size; total_sectors; name;
drvdata; }`. The filesystem talks ONLY to this interface; it never names `ata.c`
or a `0x1F0` port. `ata_block_device()` (in `ata.c`) returns a static
`block_device` whose `read`/`write` thunks chunk a 32-bit sector count into the
driver's 8-bit (≤256) per-request calls. `block_read`/`block_write` are pure
`static inline` dispatchers that **range-check before dispatching** (belt-and-
suspenders over `ata_lba28_valid`), so an out-of-range request never reaches the
driver. This is the seam a DMA/AHCI/virtio-blk backend slots into later with FAT
unchanged — and it is independently host-tested (`test_block`, 27 checks, against
a RAM-backed mock device: range/overflow/NULL edges, dispatch correctness,
error propagation).

### 2. FAT, not ext2 / ISO9660 / a bespoke format
FAT is the smallest real, widely-interoperable on-disk filesystem, and — decisive
for rule 3 — it can be **authored and cross-checked by canonical, independent
userspace tooling** (`mtools`' `mformat`/`mcopy`, present on every dev box). A
passing FAT reader is therefore validated against a filesystem produced by a
third-party tool, not a fixture our own code encoded (which would be circular).
ext2's block-group descriptors, inode tables, and indirect-block trees are a much
larger surface; ISO9660 is read-only-by-nature and useless for G-E's write goal;
a bespoke format could not be cross-checked by anything but itself.

### 3. FAT16 specifically, not FAT12 or FAT32
`fat_parse_bpb` computes `CountofClusters` and applies the **official Microsoft
FAT-type algorithm** (`< 4085 ⇒ FAT12`, `< 65525 ⇒ FAT16`, else FAT32), so all
three are *detected*; only FAT16 is *mounted*. FAT16 is the deliberate sweet spot:
- **vs FAT12:** FAT12's 12-bit entries are packed 3 nibbles per 2 bytes, so an
  entry can straddle a sector boundary and the extraction is a bit-twiddle on a
  pair of bytes — fiddly, and easy to get subtly wrong. FAT16's entries are a
  clean 2 bytes; because 512 is even, **an entry never straddles a 512-byte
  sector**, so following a cluster chain reads only the single FAT sector holding
  the entry (never the whole ~65 KiB FAT — rule 5, lightweight).
- **vs FAT32:** FAT32 has no fixed-size root directory (the root is itself a
  cluster chain), adds the `FSInfo` sector and 32-bit entry masking, and only
  exists above 65525 clusters — larger volumes than G-D/G-E need. FAT16's
  **fixed-size root-directory region** (`RootEntCnt`×32 bytes) is a flat sector
  range the reader walks directly.
FAT12/FAT32 are rejected at mount with a distinct code (`-20`) rather than
mis-read. LBA48 and larger volumes remain a later extension (rule 5).

### 4. Read-only for G-D; write is G-E
G-D reads: parse BPB, follow a cluster chain, walk the root directory, read a
file. Writing (allocation, FAT/dirent updates, `mtools` post-run cross-check) is
G-E — the same split as the driver's own read path (G-C) preceding richer I/O.

### 5. Pure/mechanism split (rule 3), no implicit `mem*` (nm-clean)
All hardware-independent logic is `static inline` in `fat.h` and host-tested with
no disk: little-endian field readers, BPB parse + layout derivation, the FAT-type
algorithm, `cluster→LBA` math, the "which FAT sector / entry-in-sector" split,
FAT16 EOC/bad detection, and the 8.3 dirent accessors (`format_name`, `pack_83`,
`name_eq`). The mechanism in `fat.c` pulls sectors through `block_read` and drives
those parsers over the real bytes. Every variable-length copy in `fat.c` uses
`fat_copy` — a byte-wise copy through **`volatile`** pointers — the same discipline
as `ipc_copy` (channel.c) and `uaccess.c`, so `-O2` cannot lower it to a `memcpy`
this freestanding kernel does not link. `nm build/kernel.elf` stays clean.

### 6. Anti-corruption boot classification (rule 7)
The boot self-test was refactored from `ata_selftest` into `storage_selftest`,
which **reads LBA 0 non-destructively and classifies it BEFORE writing a single
byte**: a FAT16 boot sector ⇒ the G-D read-only reader test (no write); an
all-zero LBA 0 ⇒ the G-C write/read-back proof on a scratch LBA; anything else ⇒
left strictly untouched. This is what lets the *same kernel* run G-C's destructive
write gate on a blank scratch disk AND G-D's read gate on a real FAT volume,
without ever scribbling on a filesystem — a root-cause design, not a flag.

### 7. A non-vacuous read gate with an independent digest (rule 1/3)
`fat_selftest()` prints what it read off disk — the root listing, `HELLO.TXT`'s
literal bytes, and a **djb2 digest over `BIG.DAT`'s 10000 bytes** — WITHOUT knowing
the expected values. `make_fat_image.py` (the single source of truth for the test
content) authors the image with `mtools`; `fat_read_test.py` recomputes the digest
and the file bytes independently and asserts equality. `BIG.DAT` at 10000 bytes /
512 spans ~20 single-sector clusters, so a correct digest is unfakeable proof the
**cluster chain was followed across boundaries**, not just a single read.

## Real QEMU evidence (2026-08-26)
Headless boot, `-accel tcg`, `-cdrom build/buddy-os.iso -boot d -drive
file=/tmp/fat_read.img,if=ide,index=0,format=raw -serial file:… -d int -D …
-no-reboot -no-shutdown -m 256M`. The image is a real FAT16 volume authored by
`mtools` (`mformat -v BUDDYFS16` + three `mcopy`s). `-boot d` forces CD-ROM boot:
the FAT image carries a `0x55AA` signature at LBA 0, so SeaBIOS would otherwise
try to boot the (non-bootable) hard disk instead of our ISO. Built with host
`gcc`/`ld` (the standing ADR-0004 deviation).

**The self-test verdict (serial):**
```
[storage] ===== v0.5 storage self-test (ATA PIO + FAT16) =====
[ata] primary master IDENTIFY: model="QEMU HARDDISK" sectors=32768 (16 MiB)
[fat] LBA 0 is a FAT boot sector — running v0.5 G-D read-only reader self-test
[fat] mount ok: FAT16 bytes/sec=512 sec/clus=1 clusters=32481
[fat] root: HELLO.TXT size=38
[fat] root: MAGIC.BIN size=8
[fat] root: BIG.DAT size=10000
[fat] root listing: 3 regular file(s)
[fat] HELLO.TXT (38 bytes): Hello from Buddy OS G-D FAT16 reader!
[fat] BIG.DAT (10000 bytes) djb2=0xb38b56e48add367d
[fat] v0.5 G-D FAT16 reader self-test: PASS
[fat] ===== end G-D self-test =====
```

**The unfakeable, out-of-band confirmations (harness):**
```
[harness] kernel mounted the volume as FAT16
[harness] root directory listed HELLO.TXT/MAGIC.BIN/BIG.DAT with exact sizes
[harness] HELLO.TXT content echoed byte-for-byte from disk
[harness] BIG.DAT djb2=0xb38b56e48add367d matches independent digest over 10000 bytes — multi-cluster FAT16 chain reassembled correctly
[harness] -d int trace: 5x#PF, 2x syscall, 0x#GP/#UD/#DF — FAT added no faults
PASS: FAT16 mount + root listing + file reads (incl. multi-cluster) verified end-to-end in QEMU
```
- **The volume was really parsed:** `clusters=32481` and the layout fields are
  derived from the mtools BPB the kernel read off LBA 0, not hard-coded.
- **The files are really there, at their real sizes:** the root walk found all
  three 8.3 names with the exact byte counts the generator wrote.
- **The multi-cluster chain was really followed:** the kernel's djb2 over the
  10000 bytes it reassembled equals the host's independent djb2 over the canonical
  content formula — bit-for-bit. The kernel never knew that number.
- **No faults introduced:** the polled, read-only FAT phase left the pre-existing
  5×#PF / 2×syscall profile and **0** #GP/#UD/#DF.

**Regression — the two other storage paths in the SAME kernel:**
- **Blank scratch disk (`ata_pio_test.py`):** LBA 0 is all-zero ⇒ the G-C
  write/read-back proof fires unchanged; the `BUDDYATA`+computed pattern is found
  in the backing image at offset 4096; `512/512 bytes match => PASS`; 5×#PF /
  2×syscall / 0 GP-UD-DF. The G-D refactor did not disturb G-C.
- **Diskless (cdrom only):** the floating-bus SKIP path fires
  (`no ATA device … — SKIP`), boot reaches `[kbd] READY`, and the full-boot
  histogram is `v=20`×4389 (timer), `v=0e`×5, `v=80`×2 — nothing else.

**Build (rules 2, 3, 8):** clean freestanding build via `CC=gcc LD=gcc`, **0
warnings** besides the benign `.note.gnu.build-id`. `nm build/kernel.elf`: **no
implicit `memcpy`/`memset`/`memmove`/`memcmp`**, no undefined symbols;
`ata_block_device`/`fat_mount`/`fat_read_file`/`fat_list_root` present. Host suite:
**15 suites, 414 checks, 0 failures** (new `test_block` **27/27** against a mock
block device; new `test_fat` **30/30** against a REAL mtools FAT16 image, incl.
the 10000-byte multi-cluster read byte-for-byte).

## Verification status
**Verified in real QEMU/TCG (2026-08-26):** the block-device seam over the ATA
driver; FAT16 detection via the real cluster-count algorithm; BPB parse + layout
derivation against an independently-authored volume; root-directory enumeration;
single-cluster and **multi-cluster** file reads byte-for-byte (via an independent
digest); the anti-corruption LBA-0 classification (FAT→read, blank→write,
else→untouched); and no new CPU faults, with the G-C and diskless paths regressed
unchanged.

**STILL NOT verified (honest remaining boundary):**
- **FAT12 / FAT32 mount rejection** — the type algorithm is host-tested, but no
  QEMU boot has attached a FAT12 or FAT32 volume to see the `-20` reject path
  fire on real hardware.
- **Subdirectories and long file names (LFN)** — the reader walks the ROOT
  directory only and skips LFN fragments; nested directories and LFN are not
  implemented.
- **Writing** — creation, allocation, FAT/dirent updates: not implemented (G-E).
- **Fragmented / non-contiguous chains, deleted-entry (`0xE5`) handling, and the
  KANJI `0x05` leading byte** — the chain-follow and format logic handle them and
  are host-tested, but the QEMU image mtools produced happens to be contiguous;
  fragmentation is UNVERIFIED on real hardware.
- **VirtualBox / bare-metal / KVM** — never run there (same standing boundary as
  ADR-0014 and F-A…G-C).
- **Concurrent access under preemption** — the self-test runs single-threaded in
  the masked window; no locking is claimed, and the three static sector buffers in
  `fat.c` are not re-entrant.

Per project policy each item above is marked UNVERIFIED rather than assumed.
G-D's requirement — *the kernel can mount a real filesystem, list a directory, and
read a named file's bytes back correctly, proven against an independently-authored
volume* — IS met and verified in QEMU; the boundary above is what "verified in
QEMU" specifically does and does not cover.

## Alternatives considered
- **FAT calling `ata_read_sectors` directly (no block seam):** rejected — welds
  the filesystem to one controller and blocks the DMA/AHCI backend ADR-0014 kept
  open. The seam cost one small struct + two inline dispatchers and made FAT
  host-testable against a mock device with no disk.
- **ext2 as the first filesystem:** rejected for G-D — block groups, inode tables,
  and indirect-block trees are a much larger surface than a directory-list-and-read
  milestone needs, and it does not advance the ubiquitous-interop goal FAT serves.
- **FAT12 or FAT32 instead of FAT16:** rejected — FAT12's byte-straddling 12-bit
  entries are error-prone; FAT32's cluster-chain root, FSInfo, and 32-bit masking
  are scope a read-a-file milestone does not need. FAT16's 2-byte (never
  straddling) entries + fixed-size root dir are the minimal correct choice, and
  the other two are still *detected* and cleanly rejected.
- **Self-encoding the test image with our own FAT writer:** rejected as circular
  (rule 3) — a reader validated against bytes its sibling code wrote proves only
  self-consistency. `mtools` is an independent, canonical authority, so a passing
  read is evidence against the real spec.
- **Serial-dumping all 10000 bytes of `BIG.DAT` for the harness to compare:**
  rejected — needlessly noisy; a djb2 digest the kernel computes from what it read
  and the harness recomputes from the canonical formula is equally unfakeable and
  compact (the multi-cluster chain cannot yield the right digest by accident).
- **A single shared sector buffer in `fat.c`:** rejected — a FAT-entry lookup
  mid-read would clobber the directory or data sector being processed; three
  distinct buffers (`dir`/`fat`/`data`) keep the read correct at ~1.5 KiB static
  cost (rule 5 is about not holding the whole 65 KiB FAT, which this honors).
