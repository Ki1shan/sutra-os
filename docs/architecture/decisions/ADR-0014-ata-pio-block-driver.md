# ADR-0014: ATA (IDE) PIO Block Driver — Polled, Primary Master, 28-bit LBA (v0.5 G-C)

## Status
Implemented, host-verified (**28/28 new host checks in `test_ata`; 13 suites,
357 checks, 0 failures total**), and **VERIFIED IN REAL QEMU (2026-08-26): a
16 MiB raw image attached as the primary-master IDE disk was IDENTIFYed
(model `QEMU HARDDISK`, 32768 sectors — exactly the image size), and a known
512-byte pattern was written to a scratch LBA and read back byte-for-byte; the
same bytes were then found in the backing image FILE at the expected offset by
an out-of-band host check.** See "Real QEMU evidence" and "Verification status"
for the exact evidence and its precise boundary (QEMU/TCG confirmed; VirtualBox
/ bare-metal / KVM / other controllers still UNVERIFIED).

## Context
v0.5's storage sub-stage (G-C) needs the kernel to get bytes on and off a real
disk — the substrate G-D's FAT reader and G-E's FAT writer sit on top of. The
question is *which* disk mechanism to implement first, out of a wide space:
PIO vs DMA; polled vs IRQ14-driven; legacy IDE/ATA vs AHCI/SATA vs NVMe vs
virtio-blk. A development-first OS at this stage needs a *correct, dependency-
free* way to move sectors before it needs a *fast* one — and it needs one whose
correctness this kernel's current runtime can actually prove.

Two hard constraints from the existing kernel shape the choice:
- **The only runtime window G-C can use is the interrupts-masked boot window**
  (before `run_preemption_demo()`'s `sti`), exactly where G-A's `device_selftest`
  and the VMM/usermode/IPC self-tests already run. A driver that *requires*
  interrupts to make progress could not be exercised there without pulling the
  whole preemption bring-up forward — scope creep G-C does not need.
- **No line is unmasked without a handler** (pic.h's standing safety rule,
  reaffirmed in G-A/G-B). An IRQ14-driven driver would have to unmask a second
  device line and add a second `__attribute__((interrupt))` handler purely to
  service an operation the CPU can equally well observe by polling a status
  register — cost with no benefit at this stage.

## Decision
Implement the **smallest disk mechanism that is provably correct in the masked
boot window**: an **ATA (IDE) PIO block driver, primary channel, master drive,
28-bit LBA, fully polled**. Each piece is a deliberate scoping choice, not an
oversight:

### 1. PIO, not DMA/AHCI/NVMe/virtio-blk
Programmed I/O moves each sector as 256 × 16-bit `inw`/`outw` on the data port
(0x1F0) — no bus-master setup, no physical-region descriptor tables, no MMIO BAR
mapping, no PCI enumeration. It is the one transfer path that needs *nothing*
this kernel does not already have (`io.h`'s `inw`/`outw`, added in G-A precisely
for "the ATA PIO data register at 0x1F0 is 16-bit"). DMA/AHCI would need PCI
config-space enumeration, MMIO mapping through the VMM, and a completion
interrupt — a large surface to add *before* there is any filesystem to justify
the throughput. Deferred, not rejected forever: the block layer G-D introduces
sits above this driver (rule 6), so a DMA/AHCI backend can replace the transfer
mechanism later without touching FAT.

### 2. Polled, not IRQ14-driven
The driver waits on the status register (BSY/DRQ/ERR) with a bounded spin rather
than sleeping on IRQ14. This is what lets `ata_selftest()` run in the masked boot
window with zero risk of an unhandled interrupt, and it honors "no line unmasked
without a handler" — we add no new IRQ line. The cost (a busy-wait) is irrelevant
for a boot-time self-test and for the single-file reads G-D will do; a real
IRQ14-driven, scheduler-blocking disk wait is the natural companion of the v0.6
scheduler-blocking work (the same place the keyboard's blocking read was
deferred to in G-B), and is explicitly deferred there.

### 3. Primary channel, master drive, 28-bit LBA
The primary channel (0x1F0-0x1F7 + control 0x3F6) master is where QEMU places an
`if=ide,index=0` disk, and 28-bit LBA addresses 2^28 sectors = 128 GiB — vastly
more than any image G-D/G-E will use. LBA48, the slave drive, and the secondary
channel are all trivial extensions of the same register sequence, added if and
when a consumer needs them (rule 5, lightweight). The **floating-bus fast path**
(status == 0xFF ⇒ no drive) makes a diskless boot — every plain `make run`, and
every prior QEMU regression that attaches only a CD — bail immediately instead of
spinning the bounded guard, and makes the ATAPI CD-ROM's non-ATA signature a
clean "not our device" rather than a hang.

### 4. Pure/mechanism split (rule 3), no implicit `mem*` (nm-clean)
The hardware-independent logic lives inline in `ata.h` and is host-tested with no
port I/O: `ata_identify_total_sectors_28` (words 60/61 dword), `ata_identify_model`
(the byte-swapped, space-padded 40-char model string), `ata_lba28_valid` (the
1..256 count, the 2^28 address ceiling, the no-wrap-past-2^28 rule, and the
within-device bound), and `ata_drivehead_lba28` (the LBA-mode drive/head byte).
The privileged mechanism in `ata.c` — status polling and the 16-bit PIO transfer
— is proven only in QEMU. The model-string extraction is a *de-interleaving
byte-swap*, not a straight `dst[i]=src[i]`, and the PIO loops read/write a
`volatile` port, so none of them is lowered by `-O2` to an implicit
`memcpy`/`memset` (the same hazard/discipline as F-B's zero-fill and F-F's copy
loops) — `nm build/kernel.elf` stays clean.

### 5. A write-then-read-back gate with independent on-disk confirmation
`ata_selftest()` (kernel_main.c) writes a computed 512-byte pattern (with a
`BUDDYATA` magic in the first 8 bytes) to a scratch LBA, reads it back into a
*poisoned* buffer, and compares byte-for-byte — so a "pass" cannot be an artifact
of stale/zero memory. The integration harness
(`tests/integration/ata_pio_test.py`) then reads the **raw image file** at the
scratch LBA's byte offset and confirms the exact pattern is physically there —
independent evidence the write reached the *backing store*, not just round-
tripped in the drive's RAM (the disk analogue of G-E's planned post-run `mtools`
cross-check). This is the non-vacuous half of the gate (rule 1/3): the kernel
verifies the round trip; the host verifies the persistence.

## Real QEMU evidence (2026-08-26)
Headless boot, `-accel tcg`, `-cdrom build/buddy-os.iso -drive
file=/tmp/ata_scratch.img,if=ide,index=0,format=raw -serial file:… -d int -D …
-no-reboot -no-shutdown -m 256M`. The image is a freshly zero-filled 16 MiB raw
file. Built with host `gcc`/`ld` as the freestanding toolchain (the standing
ADR-0004 deviation; no `x86_64-elf-gcc` in this environment).

**The self-test verdict (serial):**
```
[ata] ===== G-C ATA PIO block-driver self-test =====
[ata] primary master IDENTIFY: model="QEMU HARDDISK" sectors=32768 (16 MiB)
[ata] scratch LBA = 8 (file offset 4096)
[ata] write result: ok, read result: ok
[ata] write-then-read-back at scratch LBA: 512/512 bytes match => PASS
[ata] G-C ATA PIO block-driver self-test: PASS
[ata] ===== end G-C self-test =====
```

**The three unfakeable, out-of-band confirmations (harness):**
```
[harness] IDENTIFY model='QEMU HARDDISK' sectors=32768 (matches the 16777216-byte image)
[harness] kernel reported byte-for-byte write/read-back PASS
[harness] raw image at offset 4096 holds the exact 512-byte pattern (magic b'BUDDYATA' + computed) — the write reached the backing store
[harness] -d int trace: 5×#PF, 2×syscall, 0×#GP/#UD/#DF — ATA added no faults
PASS: ATA PIO IDENTIFY + write/read-back verified end-to-end in QEMU
```
- **IDENTIFY read the real geometry:** `sectors=32768` is *exactly* 16 MiB / 512,
  so the driver parsed IDENTIFY words 60/61 correctly against a size only the
  attached image determines; the model string decoded from the byte-swapped
  words 27..46.
- **The bytes are physically on disk:** the harness found the exact
  `BUDDYATA`+computed pattern in the image file at byte 4096 (= LBA 8 × 512) —
  the write traversed the emulated controller to the backing store.
- **No faults introduced:** the polled ATA phase is pure port I/O; the `-d int`
  trace shows the pre-existing 5×#PF / 2×syscall profile and **0** #GP/#UD/#DF.

**Diskless SKIP path + full regression (no `-drive`, cdrom only):**
```
[ata] no ATA device on the primary master (floating bus / non-ATA) — SKIP
```
The floating-bus fast path fires; boot proceeds. The whole F-A…F-F + G-A + G-B
chain reproduces unchanged in the same boot: `[pmm-smoke] PASS`, G-A device
self-test PASS (PIC IMR round-trip), VMM phase-1 `MATCH` + demand `#PF`, F-D
`hello from ring 3 via sys_write`, **F-F separation 4/4**, F-E cross-process IPC
PASS, G-B keyboard `READY` → `timeout` backstop (no injection), then the
preemption demo interleaves ids (`321112123133…` — genuine, not sequential).
**Full-boot fault histogram: `v=20`×4339 (timer), `v=0e`×5 (1 VMM demand + 4
F-F), `v=80`×2 (syscalls) — and NOTHING else.** Identical fault profile to G-B:
the ATA phase (in SKIP mode) added zero faults. No `FAIL` anywhere in serial.

**Build (rules 2, 3, 8):** clean freestanding build via `CC=gcc LD=gcc`, **0
warnings** besides the benign `.note.gnu.build-id`. `nm build/kernel.elf`: **no
implicit `memcpy`/`memset`/`memmove`/`memcmp`**, no undefined symbols,
`ata_identify`/`ata_read_sectors`/`ata_write_sectors` present. Host suite:
**13 suites, 357 checks, 0 failures** (new `test_ata` **28/28** — model
byte-swap/trim incl. empty/full-40/single-char, total-sector dword, the LBA
validator's count/address/wrap/device bounds, the drive/head byte for
master/slave and every LBA nibble).

## Verification status
**Verified in real QEMU/TCG (2026-08-26):** IDENTIFY of a real IDE disk (model +
true sector count), a byte-for-byte PIO write-then-read-back on a scratch LBA,
the bytes' persistence to the backing image file, the diskless floating-bus SKIP
path, and the unchanged fault profile + full F-A…F-F/G-A/G-B regression.

**STILL NOT verified (honest remaining boundary):**
- **VirtualBox / bare-metal / KVM** — never run there; QEMU success does not
  transitively prove them (same standing boundary as F-A…G-B and ADR-0012/0013).
- **Real ATA hardware timing quirks** — QEMU's IDE model is forgiving; a physical
  drive's BSY/DRQ timing, spin-up, and error-register semantics are UNVERIFIED.
- **Multi-sector (count > 1), the slave drive, the secondary channel, LBA48, and
  reads/writes above the 128 GiB 28-bit ceiling** — implemented-but-untested
  (count > 1) or not implemented (the rest); no consumer exercises them yet.
- **IRQ14-driven / scheduler-blocking disk I/O and DMA/AHCI** — deferred by
  design (Decision §1/§2); the block layer (G-D) keeps the seam for them.
- **Concurrent access under preemption** — the self-test runs single-threaded in
  the masked window; no locking is claimed for a preemptive multi-reader world.

Per project policy each item above is marked UNVERIFIED rather than assumed.
G-C's requirement — *the kernel can IDENTIFY a disk and move a sector's bytes to
and from it, proven against real emulated hardware and the backing store* — IS
met and verified in QEMU; the boundary above is what "verified in QEMU"
specifically does and does not cover.

## Alternatives considered
- **IRQ14-driven PIO:** rejected for G-C — it would unmask a second device line
  and add a handler to service something status-register polling already
  observes, and could not run in the masked boot window without pulling
  preemption bring-up forward. The natural home for a blocking disk wait is the
  v0.6 scheduler-blocking work (where the keyboard's blocking read also went).
- **DMA / AHCI (SATA) / NVMe / virtio-blk:** rejected as the *first* mechanism —
  each needs PCI enumeration and/or MMIO mapping and a completion interrupt,
  substantial surface to add before any filesystem justifies the throughput. The
  G-D block layer keeps the seam so one can be added later under FAT unchanged.
- **Skipping the on-disk file check (trust the kernel's own read-back):**
  rejected — a read-back alone cannot distinguish "written to the platter" from
  "cached in the drive's RAM." The out-of-band file inspection is what makes the
  persistence claim non-vacuous (rule 1), and it cost one `open()`/`seek()`/
  `read()` in the harness.
- **A bigger/CHS-rounded image to dodge geometry surprises:** unnecessary — QEMU
  reports IDENTIFY LBA capacity (words 60/61) as the exact image sector count
  independent of the CHS geometry heuristic, so `sectors == image_bytes/512`
  held exactly (32768), and asserting that exact equality is stronger evidence
  than a tolerance would be.
```
