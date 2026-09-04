# Buddy OS — Troubleshooting Knowledge Archive

A factual, cumulative record of meaningful technical problems encountered and
solved while building Buddy OS, written to be useful without any surrounding
conversation. Each entry states the symptom, what failed, the real error/log
evidence, the root cause, the investigation, the fix, the validation, and the
durable lesson or invariant a future engineer should carry forward.

**Scope and intent.** This document is deliberately independent of any chat
transcript or working session. It is maintained as clean, structured, technically
accurate context material — including as future training/context for the Buddy OS
AI model — so it must never contain invented detail, speculation dressed as fact,
or narrative that cannot be reproduced from the repository, the ADRs, the tests,
or real QEMU evidence. When a detail is not verified, it is marked UNVERIFIED
rather than asserted.

**How to use it.** Entries are grouped by area. Substantial cases that merit
independent study also exist as their own files in this directory (see *Companion
case files*). The project's decision records (`docs/architecture/decisions/ADR-*`)
remain the authority for *why* a design is shaped as it is; this archive is the
authority for *what broke, why, and how it was proven fixed*.

**Standing project invariants referenced throughout** (see the roadmap and ADRs
for the full statements):
- The kernel is freestanding: no libc, no implicit `memcpy/memset/memmove/memcmp`.
- Under Limine base revision 2, only the HHDM window and the kernel image are
  mapped; a raw physical address is not directly dereferenceable.
- Device drivers brought up in the interrupts-masked boot window are fully polled;
  no interrupt line is unmasked without a handler.
- A feature is COMPLETE only with a clean build, passing host tests where
  applicable, and real QEMU runtime evidence — never merely because it compiles.
- Verified-in-QEMU is not transitive to VirtualBox, KVM, or bare metal.

---

## Companion case files
- [`2026-08-25-stage-f-preemption-fault-cascade.md`](2026-08-25-stage-f-preemption-fault-cascade.md)
  — the v0.3 Stage F `#PF → #DF` cascade in the first timer-driven thread switch:
  two independent root causes (unmapped HHDM stack; a synthetic `iretq` frame
  missing RSP/SS), each found from real QEMU register evidence. The archetypal
  "root-cause from runtime evidence, not from guessing" case.

---

## Kernel / memory management

### KMM-1 — `physical_page_free()` accepted reserved and frame-0 addresses
- **Version/stage:** v0.2 completion audit. **Authority:** ADR-0009.
- **Symptom:** frames that were never legitimately allocatable could be "freed"
  and then handed out by a later allocation. In particular a free of an address
  inside a `RESERVED` memmap region raised `free_pages` and let the next
  `physical_page_alloc()` return that reserved address; and
  `physical_page_free((void*)0)` re-opened frame 0, after which an allocation
  provably returned physical `0x0` — indistinguishable from the `NULL`
  failure sentinel.
- **What failed:** the allocator used a single bit per frame meaning "currently
  unavailable." That one bit could not distinguish *legitimately allocated right
  now* from *never valid to allocate or free at all*. `physical_page_free()`
  only checked "is this bit free? if so, no-op" — catching double-free but
  treating every other set bit as a valid outstanding allocation.
- **Investigation:** both failure modes were *reproduced against the real `pmm.c`
  before any fix*, not theorized — the reserved-region reopen and the frame-0
  reopen were each demonstrated to yield a subsequent bad allocation.
- **Fix:** add a second, permanent `usable_bitmap` recording which frames were
  `USABLE` at `pmm_init()` time; it is set once and never modified by
  alloc/free. `physical_page_free()` checks it first and rejects a free of any
  never-USABLE frame before touching the allocated-vs-free bitmap. Frame 0's
  exclusion moved into `usable_bitmap`, so a later free cannot reopen it.
- **Validation:** host PMM suite extended to cover both rejected cases; the
  reproduced allocations no longer return reserved or `0x0` addresses.
- **Lesson/invariant:** a single "unavailable" bit conflates two distinct facts.
  Track *validity* (never changes after init) separately from *allocation state*
  (changes at runtime), and always validate the former before mutating the latter.
  A successful allocation must never be able to collide with the failure sentinel.

### KMM-2 — DMA buffers need physical contiguity and an HHDM alias to touch
- **Version/stage:** v0.5 G-F. **Authority:** ADR-0018.
- **Symptom/need:** a bus-mastering NIC (RTL8139) must be given physically
  contiguous, <4 GiB buffers, but the PMM only vended single frames, and a raw
  physical frame address is not directly dereferenceable under Limine base
  revision 2.
- **Root cause:** two independent constraints — hardware DMA requires physical
  contiguity and a 32-bit-addressable region; the CPU-side code can only read
  those bytes through the HHDM alias, not the physical address the card is
  programmed with.
- **Fix (root-cause, not a workaround):** add `physical_pages_alloc_contiguous(n)`
  / `physical_pages_free_contiguous()` — a first-fit scan of the frame bitmap for
  `n` consecutive free frames returning the first frame's physical address (always
  <4 GiB because the PMM only tracks <4 GiB, so 32-bit register writes never
  truncate). Program the card with the physical address; dereference via
  `pmm_phys_to_virt` (the HHDM alias). The RX ring is 3 contiguous pages, the TX
  slots 2.
- **Validation:** `test_pmm` extended with contiguous-allocation checks including
  a fragmentation case (a run of `n` must not span a reserved gap); the DMA path
  itself proven in QEMU by the ARP + ICMP round trip.
- **Lesson/invariant:** whenever hardware is handed a memory address, be explicit
  about *which* address space it is in. Cards see physical; the kernel sees HHDM.
  Allocate for the hardware's constraints (contiguity, width) and always
  dereference through the mapped alias.

---

## Freestanding-kernel discipline

### FS-1 — the compiler emits implicit `memcpy`/`memset` the kernel cannot link
- **Version/stage:** recurring from v0.5 G-C onward. **Authority:** ADR-0014,
  ADR-0017, ADR-0018.
- **Symptom:** at `-O2`, an ordinary array copy, `struct` assignment, or
  zero-initialization is lowered by GCC to a call to `memcpy`/`memset`/`memmove`/
  `memcmp`. In a freestanding kernel with no libc these are undefined symbols
  (link failure) or, worse, silently wrong if a stub is provided casually.
- **Root cause:** the C standard permits the compiler to synthesize `mem*` calls
  for aggregate operations even when the source contains no such call; `-ffreestanding`
  does not disable this.
- **Fix:** move bytes only through explicit `volatile` byte loops in the hot,
  driver-adjacent code (`fat_copy`, `ipc_copy`, `vfs_copy`, `rtl_copy`/`rtl_zero`,
  `net_mac_copy`) — never a lowerable array copy or struct assignment on paths
  that must stay `mem*`-free.
- **Validation:** `nm build/kernel.elf` is checked after every build to be free of
  `memcpy`/`memset`/`memmove`/`memcmp` and of undefined symbols. This check is part
  of the definition of a clean kernel build.
- **Lesson/invariant:** "I did not write `memcpy`" does not mean the binary has
  none. In a freestanding target, treat `nm`-clean as a build gate, and write byte
  movement as explicit loops in code that must not depend on libc.

---

## Filesystem

### FS-WRITE-1 — making FAT writable without breaking the "never corrupt" invariant
- **Version/stage:** v0.5 G-E. **Authority:** ADR-0016. **Commit:** 68a6f97.
- **Symptom/tension:** G-D established a load-bearing safety property — the kernel
  reads LBA 0 and, if it is a FAT16 boot sector, runs a strictly read-only path so
  it *never scribbles on a filesystem it was not authorized to touch*. G-E needed
  the opposite (create files, allocate clusters, update every FAT copy and the
  directory) on the very same code path.
- **Root cause (design, not a defect):** the hard question was not how to encode
  FAT writes (mechanical) but how to write without abandoning the invariant.
  "Intent is never itself authorization" — the mere desire to write is not a right
  to write an arbitrary volume.
- **Fix:** gate all write activity behind an explicit on-disk authorization token
  (`SCRATCH.TAG`); only a volume the operator has explicitly marked as scratch is
  ever written. Pre-existing files on that volume are still preserved.
- **Validation:** in-boot create/write round-trip *and* an independent post-run
  `mtools` cross-check of the raw image confirm the bytes are a real on-disk FAT,
  and a pre-existing `KEEP.TXT` is shown to survive byte-for-byte. The full
  fault profile is unchanged.
- **Lesson/invariant:** when a new capability directly opposes an existing safety
  invariant, do not weaken the invariant — add an explicit, checkable
  authorization gate and prove both the new capability *and* the continued
  preservation of everything the invariant protected.

---

## Networking

### NET-1 — `test_net` IPv4 case failed: fixture modeled the wrong direction
- **Version/stage:** v0.5 G-F Part B. **Authority:** this archive.
- **Symptom:** three checks in the IPv4 host test failed
  (`=== 40/43 tests passed ===`): "parse accepts the header for a reply",
  "payload offset/length reported correctly", and "wrong src/dst rejected".
- **What failed — and what did NOT:** the failure was in the *test fixture*, not in
  the code under test. The test built an IPv4 header in the **request** direction
  (`src = guest 10.0.2.15`, `dst = gateway 10.0.2.2`) but then asserted that
  `net_parse_ipv4(..., want_src = gateway, want_dst = guest, ...)` should accept it
  as a **reply**. The parser correctly rejected the mismatch (returned 0), so the
  "accept" assertion failed; the "payload offset/length" outputs were then unset;
  and the "wrong src/dst rejected" negative used `want = (guest, gateway)`, which
  *matched* the built header, so the parser correctly returned 1 where the test
  expected 0.
- **Investigation:** traced each failing assertion back to the header the fixture
  actually built. All three failures were explained by a single inverted-direction
  fixture; the checksum, build, wrong-protocol, and bad-checksum checks around them
  all passed, confirming the parser logic was sound.
- **Fix:** build the fixture header in the **reply** direction
  (`src = gateway`, `dst = guest`) — modeling exactly what the kernel parses off
  the wire — so the accept check (`want = gateway, guest → 1`), the payload
  offset/length check, and the reject check (`want = guest, gateway → 0`) are
  mutually consistent. The parser was not changed.
- **Validation:** `test_net` returned to `43/43`; the same IPv4/ICMP logic was then
  proven end-to-end in QEMU by a real ping of the SLIRP gateway with an
  independent packet-capture cross-check.
- **Lesson/invariant:** when a test fails, first decide whether the *fixture* or
  the *code under test* is wrong — do not "fix" correct code to satisfy a broken
  fixture (that would silently weaken the test). A directional protocol fixture
  should model the exact frame the production path will see (here: a received
  reply), which makes its positive and negative assertions self-consistent by
  construction.

---

## Environment / tooling

These are not defects in Buddy OS but reproducible properties of the build/test
environment that have cost time and are easy to hit again.

### ENV-1 — QEMU FAT/raw-disk boots require `-boot d`
- **Context:** v0.5 storage/integration testing (QEMU/TCG).
- **Observation:** when booting the ISO with a separate FAT/raw drive attached for
  the storage tests, the guest must be told to boot from the CD-ROM explicitly
  (`-boot d`); otherwise boot-device selection can pick the attached data disk.
- **Lesson:** pin the boot device (`-boot d`) in any QEMU invocation that also
  attaches a data drive, so the ISO under test is always what boots.

### ENV-2 — nested `wsl bash -c "…"` mangles shell `for`-loop variables to empty
- **Context:** v0.5, running host/integration tests from a Windows host via
  `wsl bash -c "cd '…' && …"`.
- **Symptom:** a loop such as `for t in a b c; do python3 tests/$t.py; done`, when
  passed through the outer double-quoted `wsl bash -c "…"` layer, expands `$t` to
  empty — every iteration runs `tests/.py` and fails with "No such file".
- **Root cause:** the loop variable is consumed by the outer quoting/escaping layer
  before the inner shell sees it, rather than being expanded by the inner loop.
- **Fix/practice:** do not use shell `for`-loops through the nested `wsl bash -c`
  layer. Issue explicit sequential commands (one invocation per item), which also
  makes each item's output attributable.
- **Lesson/invariant:** across a Windows→WSL command boundary, prefer explicit,
  fully-expanded commands over shell control flow that depends on a second level of
  quote processing.

---

## Maintenance note
Append a new entry (or a companion case file) whenever a meaningful problem is
diagnosed and fixed: record symptom, failure, evidence, root cause, investigation,
fix, validation, lesson, and version/stage/commit. Keep it factual and concise;
mark anything unproven as UNVERIFIED. Do not entangle entries with conversational
or session-specific narrative — this file is meant to stand entirely on its own.

---

## [V0.6] Preemptive Preemption Bugs and Process Clean-up Leaks
**Date**: August 2026
**Symptoms**:
- Spawning userspace processes silently failed, leaving no serial evidence of trap entry.
- Host test suite (make test) failed to compile after adding serial_write calls to scheduler.c.
- keyboard_qmp_test.py timed out after the V0.5 keyboard_demo() blocking loop was removed.
- Resource leaks occurred when process_spawn or sys_wait failed to correctly de-allocate Page Map Level 4 (PML4) physical memory for dead processes.

**Root Causes**:
1. **GCC Inline Assembly Clobbers**: The assembly stub in user/init.c utilized int  to issue the sys_spawn call. It incorrectly clobbered the string pointer in %rdi by not providing GCC with proper register constraints (e.g. " a,

---

## [V0.6] Preemptive Preemption Bugs and Process Clean-up Leaks
**Date**: August 2026
**Symptoms**:
- Spawning userspace processes silently failed, leaving no serial evidence of trap entry.
- Host test suite (`make test`) failed to compile after adding `serial_write` calls to `scheduler.c`.
- `keyboard_qmp_test.py` timed out after the V0.5 `keyboard_demo()` blocking loop was removed.
- Resource leaks occurred when `process_spawn` or `sys_wait` failed to correctly de-allocate Page Map Level 4 (PML4) physical memory for dead processes.

**Root Causes**:
1. **GCC Inline Assembly Clobbers**: The assembly stub in `user/init.c` utilized `int $0x80` to issue the `sys_spawn` call. It incorrectly clobbered the string pointer in `%rdi` by not providing GCC with proper register constraints (e.g. `"a"`, `"D"`, `"S"`, `"d"`). GCC optimized away the pointer setup, causing the kernel to receive garbage memory addresses and reject the spawn.
2. **Missing Mocks in Host Tests**: Host test C files (like `test_scheduler.c`, `test_ipc.c`) linked against real kernel files but lacked the hardware-dependent `serial.c`. Adding `serial_write` to `scheduler.c` caused `undefined reference` linker errors in the host tests.
3. **Zombie Unlink Race Condition**: Exited threads were immediately unlinked from the process's `p->threads` linked list before `sys_wait` could examine them. `sys_wait` thus had no reference to the threads' kernel stack pages and could not free them, causing a massive memory leak upon process destruction.
4. **VMM Map Failure Leaks**: If `vmm_map` failed during ELF loading, the newly allocated physical frame was left dangling and unmapped, meaning `vmm_destroy_address_space` couldn't find it to free it. Similarly, if `sys_spawn` failed after creating `p->cr3`, the address space leaked.
5. **Keyboard Idle Loop Removal**: V0.6 replaced the V0.5 blocking keyboard idle loop with the V0.6 preemption idle loop, disabling the IRQ1 initialization entirely and breaking the QMP integration test.

**Fixes**:
1. Rewrote the `sys_spawn` assembly stub using explicit GCC extended assembly constraints `("a" (SYS_SPAWN), "D" (path))` so GCC correctly preserved the `%rdi` register.
2. Added mock implementations of `serial_write`, `serial_write_hex64`, and `serial_write_dec64` into the host test suite files to resolve linkage failures.
3. Refactored `thread_exit` to decrement `t->owner->thread_count` but leave the thread linked in `p->threads` as a Zombie. `sys_wait` was updated to iterate over `target->threads` and explicitly `physical_page_free` each one.
4. Hardened `elf_load` to explicitly call `physical_page_free(frame_phys)` on `vmm_map` failure. Updated `process_spawn` to call `vmm_destroy_address_space(p->cr3)` on any initialization failure.
5. Extracted `keyboard_init()` into the V0.6 `kernel_main.c` boot sequence and added a keyboard polling mechanism directly into the kernel's idle loop, satisfying both preemption and the QMP integration test.

**Validation**:
- `tests/integration/v0.6_lifecycle_test.py` proves repeated 10-iteration spawning without any memory leaks or page faults.
- 100% of all host tests and V0.5 integration tests (ATA, FAT, VFS, NET, KBD) successfully pass concurrently with V0.6 preemption enabled.
