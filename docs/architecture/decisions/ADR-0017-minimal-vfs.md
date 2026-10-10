# ADR-0017: Minimal VFS — open/read/write/close + mount table (v0.5 G-E Part 2)

## Status
Implemented, host-verified (**32 new checks in `test_vfs`; 17 suites, 479 checks,
0 failures total**), and **VERIFIED IN REAL QEMU (2026-08-26) with two independent
layers of proof**: (A) on the same authorized scratch volume the write-core uses,
the kernel MOUNTED the FAT16 volume at `"/"`, STREAM-read the just-written
`WROTE.DAT` through `vfs_read`'s advancing per-handle cursor (6000 bytes; in-boot
djb2 `0x025f730b3f2bdbbd` — identical to the raw-FAT writer's digest, proving the
VFS read path returns the same bytes), CREATED `/VFS.TXT` **entirely through the
VFS** (`vfs_open(O_CREAT|O_WRONLY)` → several `vfs_write` chunks staged in RAM →
`vfs_close` committing the whole file, close `rc=0`), and re-opened + streamed it
back (3000 bytes; djb2 `0x0674f583a4d0b2d1` matching an out-of-band host digest);
and (B) **AFTER QEMU exited, the resulting image was mounted with `mtools` — an
external FAT stack that never ran in the kernel — and `VFS.TXT` extracted
byte-for-byte, while the pre-existing `WROTE.DAT` and `KEEP.TXT` were confirmed
intact.** The VFS phase introduced no CPU faults (5×#PF / 2×syscall / 0 #GP/#UD/#DF,
unchanged from the write-core profile), and the G-D read, G-C ATA-write, and G-E
write-core paths regressed unchanged. See "Real QEMU evidence" and "Verification
status" for the exact evidence and its boundary (overwrite, append, seek, truncate,
delete, multi-mount, subdirectories, and concurrent writers remain UNVERIFIED).

## Context
The write-core (ADR-0016) makes a FAT16 volume writable, but only through
filesystem-specific calls (`fat_create_file`, `fat_read_file`, `fat_stat`). v0.6's
shell and `init` must not call `fat.c` directly (rule 6: everything above the
filesystem should talk to a *file interface*, so a second filesystem or block
backend can be added later without rewriting userspace). G-E's second half is that
interface: a **minimal VFS** — `open`/`read`/`write`/`close` over a mount table.

The central design tension is honesty (rule 1), not mechanism. A POSIX-style handle
API *implies* capabilities the FAT layer underneath **does not have** after G-E:
incremental on-disk writes, overwrite of an existing file, `seek`, append, truncate,
delete. The write-core is deliberately **create-only and whole-file**
(`fat_create_file` refuses an existing name and writes the entire file at once — see
ADR-0016 §2). The question is therefore: *how do we expose a familiar open/write/
close API that maps HONESTLY onto a create-only backend — without faking a
byte-at-a-time on-disk writer or a silent overwrite that the storage layer cannot
actually perform?*

The same runtime constraints as the rest of v0.5 hold: the only exercise window is
the interrupts-masked boot self-test, the block driver beneath is fully polled, and
`fat.c` shares static sector buffers and is not re-entrant.

## Decision

### 1. Honest mapping onto the create-only backend (rule 1, the core decision)
The VFS maps each operation onto what the FAT layer *actually does*, and documents
the mapping rather than papering over it:
- **Reads STREAM.** `vfs_read` advances a per-handle byte cursor over
  `fat_read_file_at`; repeated reads walk the file forward until EOF (a 0-byte short
  read). This is real incremental reading.
- **Writes STAGE then COMMIT-ON-CLOSE.** `vfs_write` buffers bytes into a single RAM
  staging area; `vfs_close` commits the whole file at once via `fat_create_file`.
  **The file genuinely does not exist on disk until close, and there is no
  partial/streaming on-disk write** — that is exactly create-only semantics behind a
  handle API, not a pretend byte-at-a-time writer. Nothing about durability or
  atomicity is claimed beyond what `fat_create_file`'s dirent-last commit already
  guarantees (ADR-0016 §5).

This is the rule-1 counterpart of ADR-0016's rule-7 authorization decision: the API
is shaped to the truth of the medium, not to a convenient fiction.

### 2. Strict flag policy — refuse what the backend can't do, don't reinterpret it
Exactly two flag combinations are accepted: `VFS_O_RDONLY`, or
`VFS_O_WRONLY | VFS_O_CREAT`. `vfs_open` rejects **unknown flag bits** with
`VFS_EINVAL`, and a **valid-bits-but-unsupported combination** (e.g. plain
`VFS_O_WRONLY` = open-existing-for-overwrite, or `RDONLY|WRONLY`) with `VFS_ENOTSUP`.
Overwrite is not implemented, so accepting a plain-`WRONLY` open and silently doing
something else would *fake* it (rule 1); `ENOTSUP` is the truthful answer. A
create-open of a name that already exists returns `VFS_EEXIST` (the backend is
create-only), surfaced from a pre-open `fat_stat` peek.

### 3. Two NEW FAT primitives, so the G-D reader is left untouched (rules 7, 9)
The streaming read needs a ranged read, and the create-open needs a metadata peek.
Rather than change `fat_read_file` — whose exact behaviour is proven by the frozen
G-D checkpoint — G-E adds two new primitives beside it:
- `fat_stat(name, &size, &first_cluster)` — the root-directory lookup
  `fat_read_file` already uses, but it stops at the directory entry and reports
  metadata; it touches **no data sectors**.
- `fat_read_file_at(name, file_off, buf, cap, &out_read)` — walks the chain from the
  first cluster, **skips whole clusters** until the one holding `file_off`, then
  copies forward from the **in-cluster offset** until `cap` bytes are delivered or
  EOF. It re-walks the chain each call (no per-handle seek cache — rule 5; still only
  one sector held at a time via `fat.c`'s shared `g_fat_sec`/`g_data_sec`), which is
  correct and cheap for the small files the minimal VFS serves. Keeping
  `fat_read_file` byte-for-byte identical preserves rule 9 (the Stage-F/earlier
  checkpoints) and is a root-cause-friendly extension (rule 7) rather than a risky
  edit to proven code.

### 4. One staging buffer ⇒ one writer at a time (rule 5)
There is a single static `g_stage[VFS_MAX_FILE_BYTES]` (8 KiB) and a `g_write_fd`
owning it. A second write-open while one is in progress returns `VFS_EBUSY`.
`VFS_MAX_FILE_BYTES` is deliberately **below** FAT's 64 KiB create ceiling
(`FAT_MAX_FILE_CLUSTERS * 512`, ADR-0016): the minimal VFS serves the small files a
shell/`init` writes, and a staged write that would exceed the buffer returns
`VFS_EFBIG` rather than pretending to stream a large file. `vfs_close` releases the
handle **and** the write slot regardless of the commit result, so a failed commit
can never wedge the single writer. This matches the non-re-entrancy already true of
`fat.c` (whose static sector buffers the VFS drives): the only caller is the
single-threaded boot self-test in the masked window.

### 5. Path resolution: longest-prefix mount + flat 8.3 remainder (pure, host-tested)
`vfs_resolve` picks the **longest matching mount prefix**, then validates the
remainder as a flat 8.3 name (non-empty, contains no `/`, packs via `fat_pack_83`).
All of it — plus flag validation (`vfs_flags_ok`) and open-handle-table allocation
(`vfs_fd_alloc`) — is `static inline` in `vfs.h`, byte-loop string ops (no libc
`memcmp`/`strcmp`), and exercised with no disk in `test_vfs.c`. A single `"/"` mount
is what QEMU exercises; multi-mount longest-prefix is **structured for and
host-tested but UNVERIFIED in QEMU** (stated so it is not implied). Subdirectories
are out of scope: a remainder containing `/` is rejected.

### 5a. Bounded hierarchy and capability discovery
Every path is validated against finite limits before mount resolution: it must
be absolute, at most 64 bytes including the terminating NUL (63 path
characters), have at most 8
components, and each component is at most 12 bytes. Empty interior components
are rejected. These are safety limits for future hierarchical backends, not a
claim that the current FAT16 backend supports hierarchy.

`vfs_get_capabilities()` exposes the backend contract. FAT16 advertises file
reads, root-directory listing, and bounded create-only files, but neither
`VFS_CAP_DIR_TRAVERSE` nor `VFS_CAP_LONG_NAMES`. `vfs_list()` returns
`VFS_ENOTSUP` for a path requiring unsupported traversal and `VFS_ENOTDIR` when
the path names a regular file. Callers can therefore feature-check directory
operations instead of treating an unsupported subdirectory as empty. The exact
current limits remain root-directory-only short 8.3 names, an 8192-byte maximum
staged VFS write, and no LFN decoding.

### 6. nm-clean preserved — no implicit `mem*` (unchanged discipline)
`vfs.c` moves bytes only through `vfs_copy`/`vfs_name_copy`, byte-wise copies through
**`volatile`** pointers (so `-O2` cannot synthesize a `memcpy`/`memset`), the same
discipline as `fat_copy`/`ipc_copy`; the header string ops are hand-rolled byte
loops. The ranged read reuses `fat.c`'s existing `volatile` `fat_copy` and shared
sector buffers. `nm build/kernel.elf` stays free of
`memcpy`/`memset`/`memmove`/`memcmp`; `fat_stat`/`fat_read_file_at`/`vfs_*` are
present.

### 7. A non-vacuous VFS gate: read what the writer wrote, then create what an external tool reads (rules 1/3)
The VFS self-test proves both directions against evidence it cannot fake, layered
exactly like the write-core gate:
- **Read direction:** it STREAM-reads `WROTE.DAT` — the multi-cluster file the raw
  FAT writer laid down earlier in the *same* boot — through the VFS cursor and prints
  a djb2 over the 6000 bytes. The harness matches it against the **same** digest it
  uses for the raw write test, proving the VFS read path returns byte-identical data
  (not a second, possibly-divergent reader).
- **Write direction (the heart of the gate):** it CREATES `/VFS.TXT` entirely through
  `vfs_open`/`vfs_write`/`vfs_close`, re-reads it in-boot for a digest, and — after
  QEMU exits — the harness extracts `VFS.TXT` with **`mtools`** (an external FAT stack
  that never ran in the kernel) byte-for-byte, and confirms the pre-existing
  `WROTE.DAT`/`KEEP.TXT` are intact. If `mtools` can parse what the VFS committed, the
  commit-on-close produced a *real* on-disk FAT file, and it allocated only free space.
The pure path/flag/fd logic and the ranged-read arithmetic (skip-cluster +
in-cluster-offset) are additionally host-tested in `test_vfs.c` against a real
`mtools`-authored image, so the offset math is proven on the host before QEMU.

## Real QEMU evidence (2026-08-26)
Headless boot, `-accel tcg`, `-cdrom build/buddy-os.iso -boot d -drive
file=/tmp/vfs_test.img,if=ide,index=0,format=raw -serial file:… -d int -D …
-no-reboot -no-shutdown -m 256M`. Same real `mtools`-authored FAT16 scratch volume
as the write-core (`SCRATCH.TAG` authorization + pre-existing `KEEP.TXT`); the kernel
runs `fat_write_selftest()` (creating `WROTE.DAT`) and then `vfs_selftest()` on the
very same volume. `-boot d` forces CD-ROM boot. Built with host `gcc`/`ld` (the
standing ADR-0004 deviation).

**The self-test verdict (serial):**
```
[vfs] ===== v0.5 G-E minimal VFS self-test (open/read/write/close) =====
[vfs] mount "/" -> FAT16: rc=0
[vfs] WROTE.DAT stream-read (6000 bytes) djb2=0x025f730b3f2bdbbd
[vfs] create+write /VFS.TXT (3000 bytes via vfs_write chunks): close rc=0
[vfs] VFS.TXT read-back (3000 bytes) djb2=0x0674f583a4d0b2d1
[vfs] v0.5 G-E minimal VFS self-test: PASS
[vfs] ===== end G-E VFS self-test =====
```

**The unfakeable, out-of-band confirmations (harness):**
```
[harness] VFS mounted the volume at "/" (rc=0)
[harness] VFS stream-read WROTE.DAT djb2=0x025f730b3f2bdbbd over 6000 bytes — matches the raw-FAT digest (VFS read path returns identical bytes)
[harness] VFS created /VFS.TXT through vfs_open/write/close (close rc=0)
[harness] VFS.TXT in-boot read-back djb2=0x0674f583a4d0b2d1 matches independent digest over 3000 bytes
[harness] -d int trace: 5x#PF, 2x syscall, 0x#GP/#UD/#DF — VFS added no faults
[harness] mtools extracted VFS.TXT (3000 bytes) — byte-identical to the formula (independent on-disk confirmation the VFS created real FAT)
[harness] pre-existing WROTE.DAT survived VFS.TXT creation byte-for-byte
[harness] pre-existing KEEP.TXT survived VFS.TXT creation byte-for-byte
PASS: minimal VFS verified end-to-end in QEMU — mount, streaming read, create-through-close, in-boot read-back AND independent post-run mtools cross-check, pre-existing files preserved
```
- **The VFS read path returns the writer's exact bytes:** the VFS-streamed djb2 over
  `WROTE.DAT` equals the raw FAT writer's digest over the same 6000 bytes — the
  per-handle cursor walking `fat_read_file_at` reassembles the multi-cluster chain
  identically to the whole-file reader.
- **A file was created end-to-end through the VFS:** `/VFS.TXT` went through
  `vfs_open(O_CREAT|O_WRONLY)` → chunked `vfs_write` (staged in RAM) → `vfs_close`
  (commit), `rc=0`, and read back in-boot with a matching independent digest.
- **The VFS-created file is real on-disk FAT, not self-referential:** `mtools`, which
  never ran in the kernel, extracted `VFS.TXT` byte-for-byte after the run.
- **Nothing else was corrupted:** the pre-existing `WROTE.DAT` and `KEEP.TXT` came
  back intact — the commit-on-close allocated only free clusters/dir slots.
- **No faults introduced:** the polled VFS phase left the write-core's 5×#PF /
  2×syscall profile and **0** #GP/#UD/#DF — adding `vfs_selftest` to the SCRATCH.TAG
  path changed the fault trace by nothing (also confirmed by `fat_write_test.py`,
  which boots the identical path and still asserts exactly 5/2).

**Regression — the other storage paths in the SAME kernel (2026-08-26):**
- **G-E write-core (`fat_write_test.py`):** PASS, unchanged — `WHELLO.TXT`/`WROTE.DAT`
  created + read back, mtools cross-check, `KEEP.TXT` intact, 5×#PF / 2×syscall / 0
  GP-UD-DF (the same boot now also runs the VFS test and the profile is unchanged).
- **G-D read (`fat_read_test.py`):** unchanged — `BIG.DAT` djb2 `0xb38b56e48add367d`
  over 10000 multi-cluster bytes; same fault profile.
- **G-C ATA write/read-back (`ata_pio_test.py`):** unchanged — `BUDDYATA` pattern
  reaches the backing store at offset 4096; PASS; same fault profile.

**Build (rules 2, 3, 8):** clean freestanding build via `CC=gcc LD=gcc`, **0
warnings** besides the benign `.note.gnu.build-id`. `nm build/kernel.elf`: **no
implicit `memcpy`/`memset`/`memmove`/`memcmp`**, no undefined symbols;
`fat_stat`/`fat_read_file_at`/`vfs_reset`/`vfs_mount_fs`/`vfs_open`/`vfs_read`/
`vfs_write`/`vfs_close` present. Host suite: **17 suites, 479 checks, 0 failures**
(new `test_vfs` **32/32**: `vfs_resolve` longest-prefix + 8.3/slash/empty/NULL
rejection, `vfs_flags_ok` combinations, `vfs_fd_alloc`, and a host mirror of
`fat_read_file_at`'s skip-cluster + in-cluster-offset arithmetic over a REAL mtools
image — aligned/unaligned/cross-cluster/EOF-clamp/at-EOF/streaming reads of
`BIG.DAT`, each compared to the canonical formula).

## Verification status
**Verified in real QEMU/TCG (2026-08-26):** mount at `"/"`; a per-handle streaming
read that reassembles a multi-cluster file byte-identically to the raw reader;
create of a multi-cluster file (`VFS.TXT`, 3000 bytes) end-to-end through
`vfs_open`/`vfs_write`(chunked)/`vfs_close` with commit-on-close; the in-boot
read-back via an independent digest; the external `mtools` extraction of the
VFS-created file; pre-existing files left intact; and no new CPU faults, with the
G-D/G-C/G-E-write-core paths regressed unchanged.

**STILL NOT verified (honest remaining boundary):**
- **Overwrite / append / seek / truncate / delete** — not implemented. `vfs_write`
  only appends to the staging buffer of a freshly created file; there is no cursor
  set, no re-open-for-modify. Plain `O_WRONLY` (overwrite) is refused with
  `VFS_ENOTSUP`; `fat_create_file` refuses an existing name (`VFS_EEXIST`).
- **Multi-mount longest-prefix resolution** — `vfs_resolve` is written for it and it
  is host-tested (`/a/b.txt` under `/a/` vs `/x.txt` under `/`), but only a single
  `"/"` mount is exercised in QEMU. The prefix match is a naive string prefix (not
  path-component-aware); with only `"/"` mounted that distinction cannot bite.
- **Subdirectories** — root-directory only; a path whose in-mount remainder contains
  `/` is rejected (inherited from the create-only, root-only FAT layer).
- **Large / growable staged writes** — a staged write is bounded at
  `VFS_MAX_FILE_BYTES` (8 KiB) and returns `VFS_EFBIG` beyond it; the reject path is
  host-reasoned but not fired live in QEMU. No streaming/extend of a large file.
- **Handle-table / write-slot exhaustion on real hardware** — `VFS_EMFILE` (all
  `VFS_MAX_OPEN` handles used) and `VFS_EBUSY` (a second concurrent write-open) are
  code paths not exercised in QEMU; the self-test opens handles one at a time.
- **`fat_read_file_at` on a genuinely corrupt/cyclic chain** — the `-3` guard paths
  (chain ends before `file_off`, or exceeds the cluster count) are reasoned and
  bounded but not fault-injected in QEMU.
- **Concurrent access under preemption** — the VFS self-test runs single-threaded in
  the masked window; the single staging buffer and `fat.c`'s shared static sector
  buffers are **not re-entrant**; no locking is claimed. A real scheduler-facing,
  blocking VFS is v0.6 work.
- **VirtualBox / bare-metal / KVM** — never run there (standing boundary since
  ADR-0014 / F-A…G-E-write-core).

Per project policy each item above is marked UNVERIFIED rather than assumed. G-E's
requirement — *a real file API (open/read/write/close + a mount table) over the
FAT16 volume, with a file created through it re-read intact in the same boot and
independently confirmed real by an external FAT tool after the run, without
corrupting a pre-existing file* — IS met and verified in QEMU; the boundary above is
what "verified in QEMU" specifically does and does not cover.

## Alternatives considered
- **Faking overwrite/append/seek by read-modify-rewrite the whole file:** rejected
  (rule 1). The backend is create-only; presenting `seek`/overwrite would lie about
  what the storage layer can do (and about the atomicity/durability of a modify).
  Stage-then-commit-on-close is the honest shape for a create-only backend, and it is
  documented as such in `vfs.h` and here.
- **Silently treating plain `O_WRONLY` as create (POSIX-ish leniency):** rejected
  (rule 1) — overwrite of an existing file is not implemented, so accepting the flag
  and doing something else would fake it. `VFS_ENOTSUP` (unsupported combo) and
  `VFS_EEXIST` (create of an existing name) are the truthful answers.
- **Extending `fat_read_file` with an offset parameter instead of adding
  `fat_read_file_at`:** rejected (rules 7, 9) — it would perturb the exact reader the
  frozen G-D checkpoint proves. A new primitive beside it keeps G-D byte-for-byte
  intact and is the root-cause-clean way to add ranged reads.
- **A per-handle FAT chain/seek cursor cache:** deferred (rule 5). Re-walking the
  chain each ranged read is `O(file_off / cluster_bytes)` — negligible for the small
  files the minimal VFS serves, and it keeps the footprint at `fat.c`'s existing
  shared sector buffers (one sector held at a time). A cursor cache is a real
  optimisation for large files, which belongs with the growable-file work.
- **Multiple staging buffers / concurrent writers:** rejected for now (rule 5). One
  shared buffer with `VFS_EBUSY` on a second writer matches `fat.c`'s existing
  non-re-entrancy and the single-threaded masked-window caller; real concurrency
  needs locking and a scheduler-facing blocking API, which is v0.6.
- **Skipping the minimal VFS and having v0.6 call `fat.c` directly:** rejected
  (rule 6) — it would weld the shell/`init` to FAT specifics and to `fat.c`'s exact
  signatures, making a second filesystem or a block-backend swap a userspace rewrite.
  The thin VFS seam is the modular boundary the roadmap calls for, and it is kept
  minimal (no multi-FS framework, no VFS-level caching) so it is not speculative.
- **Registering the VFS-created file only in our own reader (no `mtools`
  cross-check):** rejected as circular (rule 3), same reasoning as ADR-0016 §7 — an
  external FAT stack extracting the exact bytes the VFS committed is the non-vacuous
  proof that commit-on-close produced a real filesystem, not one only our reader
  agrees with.
```
