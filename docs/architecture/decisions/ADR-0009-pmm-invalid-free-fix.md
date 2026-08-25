# ADR-0009: PMM Invalid-Free Fix — Distinguishing Reserved from Allocated

## Status
Accepted.

## Context
A v0.2 completion audit found that `physical_page_free()` could accept an
address that was never legitimately allocatable: any address inside a
`RESERVED` (or otherwise non-`USABLE`) memmap region, or physical address
`0x0` (frame 0), which `pmm_init()` deliberately excludes because it
collides with the `NULL` failure sentinel.

The root cause: the original bitmap used one bit per frame, meaning
"currently unavailable" — but that single bit couldn't distinguish two
different reasons a frame reads as unavailable: *"legitimately allocated
right now"* vs. *"never valid to allocate or free at all."*
`physical_page_free()`'s only check was "is this bit currently 0 (free)?
If so, no-op" — which correctly caught double-free, but treated every
other case of bit=1 as "must be a legitimate outstanding allocation,"
which was never actually verified.

Both failure modes were reproduced, not just theorized, against the
actual `pmm.c` before any fix was applied:
- `physical_page_free()` on an address inside a `RESERVED` region
  increased `free_pages` and caused a subsequent `physical_page_alloc()`
  to return that reserved address.
- `physical_page_free((void*)0)` re-opened frame 0 despite
  `pmm_init()`'s defensive exclusion, and a subsequent
  `physical_page_alloc()` provably returned real address `0x0` — a
  successful allocation indistinguishable from `NULL` failure to any
  caller.

## Decision
Add a second, permanent bitmap (`usable_bitmap`) recording which frames
were classified `USABLE` at `pmm_init()` time. This bitmap is set once
during init and never modified by `physical_page_alloc()` or
`physical_page_free()` afterward. `physical_page_free()` now checks
`usable_bitmap` first — if a frame was never USABLE, the free is rejected
outright, before the original `frame_bitmap` (allocated-vs-free) is
touched at all.

Frame 0's exclusion moved from "excluded in `frame_bitmap` only" to
"excluded from `usable_bitmap` entirely" — this is the actual fix for the
frame-0 collision, since `usable_bitmap` is never modified after init and
so cannot be reopened by a later `free()` call the way `frame_bitmap`
could.

Two additional, low-cost hardening changes made in the same pass:
- `pmm_init()`'s per-frame accounting now checks `usable_bitmap` before
  incrementing `total_usable_frames`/`free_frame_count`, so overlapping
  `USABLE` memmap entries (not something real Limine produces, per
  protocol, but cheap to guard against) can't double-count.
- An `end < start` check guards the theoretical (not realistically
  reachable with real hardware) integer-overflow case in
  `entry->base + entry->length`.

## Consequences
- `.bss` footprint for the frame bitmaps doubles, from 128 KiB to
  256 KiB (`frame_bitmap` + `usable_bitmap`, each `PMM_MAX_FRAMES / 8`
  bytes). Trivial at kernel scale.
- `physical_page_alloc()` is unchanged — it only ever scans
  `frame_bitmap` for a 0 bit, and by construction `frame_bitmap` only
  ever has a 0 bit for a frame that passed through the `usable_bitmap`
  classification correctly. No behavior change there, only in `free()`'s
  validation.
- `tests/kernel/test_pmm.c` gained three regression tests reproducing
  both original bugs plus the related "free a never-allocated-but-usable
  frame" case, all now passing (31/31 total, up from 24/24).
- A runtime smoke test (`kernel/core/kernel_main.c`) now exercises
  `physical_page_alloc()`/`physical_page_free()` against the real Limine
  memmap once per boot, reporting PASS/FAIL via serial — this is new
  coverage the host tests structurally can't provide (they only ever see
  synthetic, hand-built memmaps).

## Alternatives considered
- **Single bitmap with a third bit-state (2 bits/frame, tri-state
  free/allocated/reserved):** functionally equivalent to two separate
  bitmaps, more bit-twiddling complexity for the same 256 KiB total
  footprint. Two flat bitmaps were chosen for readability — each one
  answers exactly one question.
- **Track allocations via a free-list instead of fixing the bitmap
  approach:** rejected — same reasoning as ADR-0008 (free-list adds
  complexity the bitmap doesn't need), and the bug was in the
  *free-validation* logic, not inherent to bitmaps as a strategy.
