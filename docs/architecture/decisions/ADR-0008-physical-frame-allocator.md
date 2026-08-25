# ADR-0008: Physical Frame Allocator — Bitmap, Static, 4GiB Ceiling

## Status
Accepted.

## Context
v0.2 needs a physical frame allocator sitting on top of the Limine
memory map, per the v0.2 spec's §6-7. The spec explicitly permits
choosing "bitmap, free-list, or another appropriate mechanism" and asks
that the choice be documented, and explicitly warns against "prematurely
implement[ing] a sophisticated allocator."

## Decision
Bitmap allocator, one bit per 4K frame, tracking physical addresses
`0x0` through `4GiB`, stored as a single statically-sized array in
kernel `.bss` (128 KiB, since 4GiB / 4096 bytes-per-page / 8 bits-per-byte
= 131072 bytes).

## Rationale
- **Bitmap over free-list**: a bitmap needs no separate metadata storage
  scheme, no linked-list pointers living inside free pages themselves
  (which a free-list allocator typically does, and which adds real
  complexity around "what if a freed page is about to be reused for
  something that reads it before it's overwritten"). For v0.2's actual
  requirement — correct classify/allocate/free, nothing more — a bitmap
  is the simpler mechanism that's still fully correct, matching "do not
  prematurely implement a sophisticated allocator."
- **Static array, not dynamically placed**: many hobby-OS PMM
  implementations place the bitmap itself inside the largest usable
  memory region found at runtime (a bootstrapping problem: you need
  memory to track memory). v0.2 sidesteps this entirely by giving the
  bitmap a fixed, compile-time size in `.bss` — it's just kernel data,
  already covered by the kernel's own loaded image, no chicken-and-egg
  placement logic needed. This is a deliberate simplicity choice
  appropriate to v0.2's stated scope, not an oversight; a self-hosting
  bitmap placement is a reasonable thing to revisit only if a later
  milestone's actual memory needs exceed what a static array can
  reasonably cover.
- **4GiB tracking ceiling**: bounds the static array to a fixed,
  reasonable size (128 KiB) instead of needing to size it against
  whatever RAM a given machine happens to report. Physical memory above
  4GiB is simply not tracked — never allocated (safe), just not usable.
  v0.2's own test VMs run with 256MB (see Makefile's `-m 256M`), so this
  is nowhere near a practical constraint yet; documented as a known
  limitation to revisit if a future milestone's workload needs it, not
  treated as acceptable forever.

## A real bug this design surfaced (see git history / test_pmm.c)
Initial implementation let physical address `0x0` (frame 0) be
allocatable whenever a memmap entry claimed it as `USABLE`. Since
`physical_page_alloc()` uses `NULL` (`0x0`) as its failure sentinel, a
legitimate allocation of frame 0 would have been indistinguishable from
exhaustion to every caller. Caught by `tests/kernel/test_pmm.c` against a
fabricated memmap (real Limine memmaps never actually produce this
scenario — protocol guarantees address 0 through `0x1000` is never
marked usable — but the allocator shouldn't rely solely on that
guarantee holding). Fixed in `pmm_init()`: frame 0 is now unconditionally
excluded from the free set regardless of what any given memmap entry
claims, and `tests/kernel/test_pmm.c` carries a permanent regression test
for exactly this case.

## Consequences
- `physical_page_alloc()`'s linear scan-from-0 is O(n) worst case per
  call. Not optimized — acceptable for v0.2's scope, worth revisiting
  (next-fit pointer, free-list hybrid, etc.) only once an actual
  workload shows it matters, not preemptively.
- Kernel memory safety (v0.2 spec §8) is achieved almost entirely by one
  mechanism: only ever clearing bits for memmap regions explicitly typed
  `LIMINE_MEMMAP_USABLE`. The kernel image, framebuffer, ACPI regions,
  and bootloader-reclaimable memory are never typed `USABLE`, so they're
  protected automatically by never being considered in the first place —
  no separate "exclude the kernel image" bookkeeping was needed.
- Paging is explicitly untouched by this milestone — see
  `kernel/mm/memory.c`'s `paging_init()`, which documents (rather than
  replaces) the existing Limine-provided page tables the kernel continues
  to run under. `physical_page_alloc()` returns valid pointers today only
  because they happen to fall inside Limine's existing identity map
  (ADR-0006) — a future VMM (likely v0.4) will need to actually map
  physical frames returned by this allocator into new address spaces
  rather than assume they're already valid pointers everywhere.

## Alternatives considered
- **Buddy allocator**: rejected for v0.2 — solves a fragmentation
  problem (efficiently allocating variable-sized contiguous runs) that
  v0.2 doesn't have yet, since nothing in this milestone allocates more
  than single pages. Worth considering once a real multi-page allocation
  need appears (kernel heap, v0.2's own explicit non-goal, or process
  page tables in v0.3+).
- **Free-list allocator**: rejected — see "bitmap over free-list" above.
