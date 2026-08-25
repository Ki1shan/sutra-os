# ADR-0006: Limine Version Pin and Base Revision Choice

## Status
Accepted.

## Context
Phase 1 required (a) pinning an exact Limine release, and (b) deciding
which Limine boot-protocol base revision v0.1 requests. Neither was fully
resolved in Phase 0.

## Decision — version pin
**Limine v12.5.1**, binary branch `v12.x-branch-binary`. Verified via live
web search on 2026-08-12 (not trusted from training memory, since the
implementing environment's knowledge of "the latest Limine release" could
easily be stale — Limine ships frequent point releases). See
`boot/limine/README.md` for the vendoring command and a note on what to do
if this branch has since been superseded.

## Decision — base revision
v0.1 requests **base revision 2**, not the higher revisions (3+)
recommended for new projects by the current protocol spec.

## Rationale
Per the Limine boot protocol (`PROTOCOL.md`), base revisions 0-2
unconditionally identity-map (and HHDM-map) the first 4GiB of physical
memory regardless of memory-map region type. Base revision 3 drops this:
only memory-map regions of "complying types" stay mapped in the direct
map, and VGA text memory (0xB8000) is not guaranteed to be among them.

v0.1's console driver (`kernel/drivers/vga_console.c`) writes directly to
physical address 0xB8000. Doing that safely under base revision 3 would
require also implementing the HHDM (Higher Half Direct Map) feature
request — a real request/response struct whose exact layout this
implementation environment could not verify against the official
`limine.h` (no network access; see the warning in
`kernel/include/limine.h`). Requesting base revision 2 instead avoids
needing that struct at all, at the cost of using a revision the protocol
spec calls deprecated.

This is a legitimate example of the base-revision tradeoff v0.1's own
minimalism goal argues for: revision 2 is simpler and lower-risk for a
kernel that does two things (print, halt); revision 3 is the "correct"
long-term target but pulls in more protocol surface than this milestone
needs.

## Consequences
- v0.1 kernel code is written against base revision 2 semantics.
- **This is explicitly not permanent.** The next time this codebase
  touches paging or console output (most likely v0.2, when a real memory
  manager needs an accurate memory map, or when a framebuffer console
  replaces VGA text mode), base revision should move to 3, and
  `vga_console.c`'s physical-address assumption must be revisited at the
  same time — either replaced with an HHDM-relative address or replaced
  entirely if the console driver changes.
- `kernel/include/limine.h` is a hand-derived minimal subset, not the
  official header — flagged for replacement once Limine is actually
  vendored (see `boot/limine/README.md`).

## Runtime verification (2026-08-12)
Booted successfully under QEMU with the pinned v12.5.1 binaries. Limine's
own verbose serial log reported `Base revision: 0` and `Requests count:
0`. Initial read of this was wrong and was corrected after fetching the
actual `PROTOCOL.md`: per spec, a bootloader that supports the requested
base revision **must set the tag's 3rd component to 0** as a success
signal — it is not a fallback-to-legacy-revision-0 indicator. `Requests
count: 0` is separately and correctly reporting zero Limine *feature*
requests (framebuffer/HHDM/memmap/etc.), which this kernel deliberately
makes none of. Both log lines reflect a correctly-processed base revision
2 request, not a failure. See
`docs/development/v0.1-implementation-status.md` for the full boot log
and updated test matrix.

## Alternatives considered
- **Base revision 3 + explicit HHDM request now:** rejected for v0.1 —
  correct long-term choice, but requires transcribing a real protocol
  struct from memory with no way to verify it in this environment, which
  is exactly the kind of unverified-detail risk this project's own Phase 1
  instructions ask to avoid ("if a dependency cannot be verified,
  explicitly report it"). Revisit once the real `limine.h` is vendored.
