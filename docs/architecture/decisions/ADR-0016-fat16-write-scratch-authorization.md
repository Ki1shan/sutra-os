# ADR-0016: FAT16 Create/Write + SCRATCH.TAG Write Authorization (v0.5 G-E)

## Status
Implemented, host-verified (**33 new checks in `test_fat_write`; 16 suites, 447
checks, 0 failures total**), and **VERIFIED IN REAL QEMU (2026-08-26) with two
independent layers of proof**: (A) the kernel CREATED `WHELLO.TXT` and the
multi-cluster `WROTE.DAT` (6000 bytes) on a real FAT16 volume attached as the
primary-master IDE disk and read both back intact in the SAME boot — `WROTE.DAT`'s
in-boot djb2 (`0x025f730b3f2bdbbd`) matched an out-of-band host digest bit-for-bit;
and (B) **AFTER QEMU exited, the resulting image was mounted with `mtools` — an
external FAT stack that never ran in the kernel — and `WROTE.DAT`/`WHELLO.TXT`
extracted byte-for-byte, while the pre-existing `KEEP.TXT` was confirmed intact.**
The write phase introduced no CPU faults (5×#PF / 2×syscall / 0 #GP/#UD/#DF), and
the G-D read and G-C ATA-write paths regressed unchanged. See "Real QEMU evidence"
and "Verification status" for the exact evidence and its boundary (overwrite,
append, delete, subdirectories, growable files, fragmentation-aware allocation, and
concurrency remain UNVERIFIED).

## Context
G-D (ADR-0015) can mount a real FAT16 volume and read a named file. G-E must make
the filesystem *writable*: create a new file — allocate a cluster chain, write the
data, keep every FAT copy in sync, and add a directory entry — and prove the bytes
are a real on-disk FAT, not merely self-consistent in RAM.

This collides head-on with G-D's load-bearing safety property. ADR-0015 §6 built
an **anti-corruption boot classification**: `storage_selftest` reads LBA 0 and, if
it is a FAT16 boot sector, runs a strictly READ-ONLY path — the kernel *never
scribbles on a filesystem*. G-E needs the opposite on the very same code path. The
central design question is therefore not "how to write FAT16" (that is mechanical)
but **"how does the kernel write to a FAT volume without abandoning the invariant
that it must never corrupt one it wasn't authorized to touch?"** — a rule-7
(root-cause over workaround) and philosophy question ("intent is never itself
authorization"), not just an encoding one.

The same constraints from G-C/G-D still hold: the only runtime window is the
interrupts-masked boot window, and the block driver underneath is fully polled.

## Decision

### 1. An on-disk `SCRATCH.TAG` write-authorization marker (rule 7, the core decision)
The kernel writes to a FAT16 volume **only if its root directory contains a regular
file named `SCRATCH.TAG`**. `storage_selftest`, after a successful mount, calls
`fat_file_exists(&fs, "SCRATCH.TAG")`:
- **present ⇒** the volume's author *opted in* to being a scratch disk ⇒
  `fat_write_selftest()` (create files);
- **absent ⇒** the unchanged G-D `fat_read_selftest()` (never writes a byte).

This is a **root-cause reconciliation**, not a flag bolted on: the authorization
lives *on the medium being written to*, placed there by whoever owns the disk, so
the G-D invariant ("never corrupt a filesystem you weren't told you may modify")
is preserved *by construction* — a real user's FAT volume (no marker) still takes
the read-only path on the identical kernel. It is the concrete, mechanical form of
the standing project philosophy that **authorization must be explicit and cannot be
inferred** — the kernel does not decide on its own that a disk is safe to write; it
requires an out-of-band token that only the disk's owner can have placed. The read
fixture (`build_image`, no marker) keeps `fat_read_test.py` on the read path; the
write fixture (`build_scratch_image`) carries the marker plus a pre-existing
`KEEP.TXT` the writer must not clobber.

### 2. Create-only, root-directory-only scope (rule 5)
G-E implements exactly one new operation: create a new regular file in the root
directory. **No overwrite, append, delete, truncate, or subdirectory creation.**
`fat_create_file` refuses a name that already exists (`-31`) rather than modifying
in place — so it can never partially rewrite an existing file's chain, and the only
disk regions it ever mutates are *free* clusters and *free* directory slots. This
keeps the write surface minimal and the safety argument small enough to state
completely (below). Overwrite/append/delete and subdirectories are later work.

### 3. Every FAT copy is kept identical (dual-FAT correctness)
A FAT volume stores `num_fats` (here 2) identical copies of the FAT. The writer
updates the entry **in every copy** (`fat16_write_fat_entry` loops
`copy = 0..num_fats-1`), each via a read-modify-write of just the *single 512-byte
sector* holding that entry (`fat16_entry_sector_in_copy`) — never the whole ~65 KiB
FAT (rule 5). Keeping the copies in agreement is exactly what makes an independent
checker (`mtools`, `chkdsk`) accept the volume; a writer that touched only FAT #0
would produce a filesystem that fails verification even though it round-trips in
our own reader. The QEMU cross-check (B) is what proves this is right.

### 4. Two-phase allocation — no leak on ENOSPC (rule 7, crash-safety)
Allocation is split so a shortfall cannot corrupt anything. **Phase A**
(`fat16_find_free_clusters`) scans FAT copy 0 for the N free (`0x0000`) entries the
file needs and records their numbers **without modifying a single entry** — so if
the volume has fewer than N free clusters the function returns `-30` (ENOSPC) with
the FAT *completely untouched*. Only **Phase B** (after the data is written) commits
the chain. There is no window in which a half-allocated chain exists on disk from a
failed allocation.

### 5. Safe commit order: data → FAT chain → directory entry LAST (rule 7)
The three on-disk mutations happen in a deliberate order so that any interruption
leaks at worst an unreferenced cluster chain — never a directory entry pointing at
unwritten or half-written data:
1. **write the data clusters** (each sector zero-filled first, then the live bytes
   copied over, so the tail sector is padded with zeros, not stale RAM);
2. **link the FAT chain** in every copy (each cluster → next, last = EOC `0xFFFF`);
3. **write the directory entry LAST** — the entry is the *commit point*. Until it
   lands, the file does not exist to any reader (`fat_read_file`/`mtools` won't find
   the name), so a crash between steps 1–2 and 3 is invisible: the clusters are
   linked but unreferenced (reclaimable by a future `chkdsk`), and no reader is ever
   handed a dirent that points at garbage. This mirrors how real FAT drivers order
   the commit and is the honest crash-safety story for a create.

### 6. nm-clean preserved — no implicit `mem*` (unchanged discipline)
The freestanding kernel links no `memcpy`/`memset`/`memmove`/`memcmp`. The write
path holds to it: the new little-endian writers (`fat_wr16`/`fat_wr32`) and
`fat_dirent_set_fields` use **only individual byte stores and `fat_wr*`** (never a
bulk copy); the per-sector zero-fill before a data write is a hand-rolled loop
through a **`volatile uint8_t *`** (so `-O2` cannot synthesize a `memset`); and the
8.3 name is written with the existing `volatile` `fat_copy`. Together the name copy
(bytes 0–10) and `fat_dirent_set_fields` (bytes 11–31) initialise all 32 dirent
bytes with no fill call. `nm build/kernel.elf` stays clean; the pure write helpers
are all `static inline` in `fat.h` and host-tested with no disk.

### 7. A non-vacuous write gate: in-boot round-trip AND independent external readback (rules 1/3)
A writer that only reads back its own writes proves the bytes are *self-consistent*,
not that they are a *real filesystem*. G-E therefore proves both, in layers:
- **In-boot (A):** the kernel creates `WHELLO.TXT` (a known line) and `WROTE.DAT`
  (6000 bytes of `(i*37+11)&0xFF`, multi-cluster at 1-sector clusters), then reads
  each back and prints `WHELLO`'s literal bytes and a **djb2 digest over
  `WROTE.DAT`** — *without knowing the expected values*. `fat_write_test.py`
  recomputes both independently and asserts equality.
- **Post-run, external (B) — the heart of the gate:** after QEMU exits, the harness
  mounts the *resulting* image with `mtools` (`mcopy`) — a canonical, third-party
  FAT implementation — and extracts `WROTE.DAT` and `WHELLO.TXT`, byte-comparing to
  the formula/text, and extracts the pre-existing `KEEP.TXT` to confirm the writer
  did not clobber it. If `mtools` can parse and extract what the kernel wrote, the
  on-disk FAT (BPB-consistent chain across both FAT copies, valid dirent, correct
  cluster data) is *real*, not just something our own reader happens to agree with.
  The pure host mirror of the write logic (`test_fat_write.c`) runs the same create
  over a real mtools-authored image and additionally asserts both FAT copies agree
  and the pre-existing files are untouched.

## Real QEMU evidence (2026-08-26)
Headless boot, `-accel tcg`, `-cdrom build/buddy-os.iso -boot d -drive
file=/tmp/fat_write.img,if=ide,index=0,format=raw -serial file:… -d int -D …
-no-reboot -no-shutdown -m 256M`. The image is a real FAT16 volume authored by
`mtools` carrying `SCRATCH.TAG` (write authorization) + a pre-existing `KEEP.TXT`.
`-boot d` forces CD-ROM boot (the FAT image has a `0x55AA` signature at LBA 0).
Built with host `gcc`/`ld` (the standing ADR-0004 deviation).

**The self-test verdict (serial):**
```
[fat] SCRATCH.TAG present — running v0.5 G-E FAT16 WRITE self-test (authorized scratch disk)
[fat] mount ok: FAT16 bytes/sec=512 sec/clus=1 clusters=32481
[fat] create WHELLO.TXT (29 bytes): rc=0
[fat] WHELLO.TXT read-back (29 bytes): Buddy OS G-E wrote this file.
[fat] create WROTE.DAT (6000 bytes): rc=0
[fat] WROTE.DAT read-back (6000 bytes) djb2=0x025f730b3f2bdbbd
[fat] v0.5 G-E FAT16 writer self-test: PASS
[fat] ===== end G-E write self-test =====
```

**The unfakeable, out-of-band confirmations (harness):**
```
[harness] kernel detected SCRATCH.TAG and entered the G-E write self-test
[harness] both creates reported rc=0 (WHELLO.TXT, WROTE.DAT)
[harness] WHELLO.TXT read back in-boot with exact content
[harness] WROTE.DAT in-boot read-back djb2=0x025f730b3f2bdbbd matches independent digest over 6000 bytes
[harness] -d int trace: 5x#PF, 2x syscall, 0x#GP/#UD/#DF — write added no faults
[harness] mtools extracted WROTE.DAT (6000 bytes) — byte-identical to the formula (independent on-disk confirmation)
[harness] mtools extracted WHELLO.TXT — byte-identical to the known text
[harness] pre-existing KEEP.TXT survived the writes byte-for-byte
PASS: FAT16 create/write verified end-to-end in QEMU — in-boot round-trip AND independent post-run mtools cross-check, pre-existing file preserved
```
- **The write path was really taken by design, not by luck:** the kernel detected
  `SCRATCH.TAG` on the medium and *chose* the write self-test; the read fixture
  (no marker) still takes the read path on the identical kernel.
- **The multi-cluster file was really written and re-read:** the kernel's in-boot
  djb2 over the 6000 bytes it read back equals the host's independent djb2 — the
  chain it allocated, wrote, linked, and followed is correct end-to-end.
- **The on-disk FAT is real, not self-referential:** `mtools`, which never ran in
  the kernel, parsed the written volume and extracted both files byte-for-byte —
  independent evidence the BPB-consistent chain (in *both* FAT copies) and dirent
  are spec-correct.
- **Nothing else was corrupted:** the pre-existing `KEEP.TXT` came back intact —
  allocation and commit stayed strictly within free space.
- **No faults introduced:** the polled write phase left the pre-existing 5×#PF /
  2×syscall profile and **0** #GP/#UD/#DF.

**Regression — the other storage paths in the SAME kernel (2026-08-26):**
- **G-D read (`fat_read_test.py`):** unchanged — FAT16 mount, root listing, and the
  10000-byte multi-cluster `BIG.DAT` djb2 (`0xb38b56e48add367d`) all still match;
  5×#PF / 2×syscall / 0 GP-UD-DF. The `SCRATCH.TAG` dispatch left the read path
  untouched (its fixture has no marker).
- **G-C ATA write/read-back (`ata_pio_test.py`):** unchanged — the `BUDDYATA`
  pattern reaches the backing store at offset 4096; PASS; same fault profile.

**Build (rules 2, 3, 8):** clean freestanding build via `CC=gcc LD=gcc`, **0
warnings** besides the benign `.note.gnu.build-id`. `nm build/kernel.elf`: **no
implicit `memcpy`/`memset`/`memmove`/`memcmp`**, no undefined symbols;
`fat_create_file`/`fat_file_exists` present. Host suite: **16 suites, 447 checks,
0 failures** (new `test_fat_write` **33/33** against a REAL mtools FAT16 image —
create simulation with byte-for-byte readback, dual-FAT-copy agreement, chain/EOC,
LE writers, dirent-field round-trip, empty file, duplicate refusal, and the
pre-existing files left intact).

## Verification status
**Verified in real QEMU/TCG (2026-08-26):** the `SCRATCH.TAG` authorization
dispatch (write path chosen only when the marker is present; read path otherwise);
create of a single-cluster file (`WHELLO.TXT`) and a **multi-cluster** file
(`WROTE.DAT`, 6000 bytes) into free space; the safe commit order; dual-FAT-copy
updates (proven by an external `mtools` readback, not just our own reader);
allocation staying within free space (pre-existing `KEEP.TXT` intact); the in-boot
round-trip via an independent digest; and no new CPU faults, with the G-D read and
G-C write paths regressed unchanged.

**STILL NOT verified (honest remaining boundary):**
- **Overwrite / append / truncate / delete** — not implemented; `fat_create_file`
  is create-only and refuses an existing name (`-31`).
- **Subdirectory creation** — root-directory only; no directory-entry creation in
  a nested directory, and no `.`/`..` handling.
- **Growable / very large files** — a create is bounded at `FAT_MAX_FILE_CLUSTERS`
  (128 clusters = 64 KiB at 1-sector clusters); larger returns `-33`. Files are
  written whole from a caller buffer; there is no streaming/extend path.
- **ENOSPC (`-30`), root-dir-full (`-32`), and oversize (`-33`) on real hardware** —
  the two-phase allocation and the up-front slot scan are host-tested, but no QEMU
  boot has filled a volume/root directory to see these reject paths fire live.
- **Fragmentation-aware allocation** — `fat16_find_free_clusters` takes the first N
  free clusters in ascending order; on a fresh volume that is contiguous. Allocating
  *around* existing files (a genuinely fragmented free list) is exercised only in
  the host test (which creates into a volume that already holds three files), not
  yet in QEMU.
- **Crash-consistency in practice** — the commit order *bounds* the damage of an
  interruption to a leaked chain by design, but no fault was actually injected
  mid-create in QEMU to observe recovery; the claim is architectural, not yet
  empirically fault-tested.
- **Concurrent access under preemption** — the write self-test runs single-threaded
  in the masked window; `fat.c` shares three static sector buffers and is **not
  re-entrant**; no locking is claimed.
- **FAT12 / FAT32 writing** — out of scope (only FAT16 is mounted at all; ADR-0015).
- **VirtualBox / bare-metal / KVM** — never run there (standing boundary since
  ADR-0014 / F-A…G-D).

Per project policy each item above is marked UNVERIFIED rather than assumed. G-E's
requirement — *the kernel can create a file on a real FAT16 volume, and the written
bytes are a genuine, independently-parseable on-disk filesystem, proven by an
external FAT tool after the run, without corrupting a pre-existing file* — IS met
and verified in QEMU; the boundary above is what "verified in QEMU" specifically
does and does not cover.

### 8. VM-first crash recovery journal (v0.8)

The FAT mechanism now records every create/replace metadata mutation in a
bounded, checksummed record in the unused boot-code area of sector 0
(`SFJ1`). The record contains the target directory slot, its prior 32-byte
entry, and bounded old/new cluster chains. The ordering is:
`journal prepared → data → journal data → FAT copies → journal FAT → directory
entry → journal DIR → release old chain → clear journal`.

On the next mount, an intact record is either rolled back (the directory entry
was not published) or completed (a replacement whose new entry was published).
An invalid or out-of-range record fails the mount rather than guessing or
performing unrestricted writes. The static chain bound is now 64 clusters so
the complete recovery record fits in the 376-byte journal window; this also
bounds recovery work and the existing writer's memory. The journal is only for
FAT metadata; data-sector torn writes remain detectable by the post-commit
readback and require the existing external image check.

## Alternatives considered
- **A build-time flag or kernel command-line switch to enable writing:** rejected —
  it puts the authorization in the *kernel's* configuration, not on the *medium*,
  so the same "write-enabled" kernel would corrupt any FAT disk it booted against.
  The `SCRATCH.TAG` marker binds the authorization to the specific disk its owner
  prepared, which is what actually preserves the G-D invariant (and matches the
  standing philosophy that authorization is explicit and per-target, never a global
  mode the kernel grants itself).
- **Writing only FAT copy #0** (relying on our own reader, which reads copy 0):
  rejected — the volume would fail any external checker and diverge under any other
  OS; correctness against the *spec* (proven by the `mtools` cross-check) requires
  every copy to agree. The cost is one extra sector RMW per entry (2 copies), which
  is negligible.
- **One-phase allocate-and-link (mark clusters used as they are found):** rejected —
  a mid-scan ENOSPC would leave a partially linked chain on disk with no directory
  entry, i.e. a leak created by a *failed* operation. The two-phase split makes a
  shortfall a pure no-op on the FAT.
- **Writing the directory entry first (so the file "appears" immediately):**
  rejected — inverts the crash-safety guarantee: a crash before the data/FAT writes
  would leave a dirent pointing at unallocated or stale clusters, i.e. a readable
  file full of garbage. The dirent-last order makes the create atomic from a
  reader's perspective.
- **Self-checking the write with only our own `fat_read_file` (no `mtools`):**
  rejected as circular (rule 3) — proves self-consistency, not spec-correctness. An
  independent external FAT stack extracting the exact bytes is the non-vacuous
  evidence; the in-boot digest is kept as well because it additionally proves the
  bytes survived a full write→read round-trip inside the kernel.
- **Loading the whole FAT into RAM to allocate/link (simpler bookkeeping):**
  rejected (rule 5) — the FAT is ~65 KiB; the read-modify-write of the single
  512-byte sector holding each entry (per copy) keeps the writer's footprint at the
  same three static sector buffers the reader uses, holding at most one sector per
  purpose at a time.
- **A real timestamp on created entries:** rejected for now — the kernel has no
  wall clock in the masked boot window, so a *constant* in-range date/time
  (`FAT_FIXED_DATE` = 2026-01-01) is the honest choice (and is documented as not a
  real modification time) rather than fabricating a plausible-looking one (rule 1).
