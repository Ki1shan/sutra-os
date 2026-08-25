# ADR-0007: Console Migration — VGA Text Mode to Limine Framebuffer

## Status
Accepted.

## Context
v0.1's original console wrote directly to physical address `0xB8000`
(legacy VGA text buffer), relying on Limine base revision ≤2's
unconditional low-memory identity map (ADR-0006). This worked in QEMU.
In VirtualBox, testing showed the kernel reached `kernel_main()` and
serial output was correct (proven via serial capture — see
`v0.1-implementation-status.md`), but the VGA text write did not produce
a usable display: VirtualBox's SeaBIOS/VBE path does not guarantee the
same legacy text-mode framebuffer layout QEMU's does at the addresses/
mode the kernel assumed.

## Decision
Replace the direct-0xB8000 driver with a proper Limine framebuffer
console: request `LIMINE_FRAMEBUFFER_REQUEST_ID`, read the first
framebuffer's actual `address`/`width`/`height`/`pitch`/`bpp` from the
response Limine fills in, and render an 8x8 bitmap font (3x scaled for
readability) directly into that framebuffer.

## Rationale
The framebuffer request is bootloader/firmware-negotiated — Limine talks
to the actual VBE/GOP interface present on whatever platform it's running
under and reports back real parameters, rather than the kernel assuming a
fixed legacy layout that may or may not be honored by a given firmware
implementation. This is the correct general fix, not a VirtualBox-specific
workaround: it also makes v0.1 robust to QEMU firmware/mode differences it
happened to get away with by luck before.

Two specific correctness details, both flagged for verification during
the repair rather than assumed:
- **Row stride is `pitch / 4` (bytes-per-pixel), not `width`.** Pitch may
  include row padding; assuming `pitch == width * 4` is a latent bug even
  if it happens to hold on a given platform. Confirmed against the OSDev
  Limine Bare Bones reference example, which uses this exact
  `pitch / 4` indexing.
- **Foreground/background chosen as all-bits-set / all-bits-clear**
  (`0xFFFFFFFF` / `0x00000000`), which is correct regardless of the
  platform's actual R/G/B mask layout — no need to decode
  `red_mask_shift` etc. for a pure white-on-black boot message. A future
  console that needs real colors would need to honor those masks; v0.1
  does not.

## Consequences
- `kernel/drivers/vga_console.c` now depends on `kernel/include/limine.h`
  containing the framebuffer request/response structs, not just the base
  revision tag. The real repo's already-vendored official header covers
  this; this sandbox's minimal header was extended to match for local
  sanity-compilation only (see that file's header comment).
- `kernel/arch/x86_64/linker.ld` gained a `.limine_requests` output
  section (developer discoverability, not protocol-required — the base
  revision tag and framebuffer request can be found anywhere 8-byte
  aligned per protocol) and explicit `PHDRS` splitting `.text`/`.rodata`/
  `.data`+`.bss` into separate RX/R/RW segments, resolving the
  `LOAD segment with RWX permissions` linker warning as a permissions-only
  change with no effect on load addresses.
- If a framebuffer isn't available or isn't 32bpp, `vga_console_write()`
  becomes a no-op rather than crashing — serial remains authoritative in
  that case. This wasn't true of the old driver (a bad 0xB8000 write
  would just corrupt whatever was actually there, not fail loudly or
  gracefully) and is a genuine robustness improvement, not scope creep.

## Alternatives considered
- **Keep VGA text mode, debug why VirtualBox's layout differs:** rejected
  — even if a specific VirtualBox quirk were found and worked around, the
  underlying fragility (assuming a fixed physical layout instead of
  asking the bootloader what's actually there) would remain for the next
  platform difference. The framebuffer request is barely more code and
  removes the whole class of problem.
