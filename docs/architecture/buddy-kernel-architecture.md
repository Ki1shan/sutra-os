# Buddy Kernel — Architecture (v0.1 + v0.2 scope)

## Status
**v0.1.0 complete.** Boots and halts cleanly on both QEMU and
VirtualBox, confirmed visually (framebuffer console legible on both) and
via serial. Two real bugs were found and fixed during bring-up rather
than everything working first try — see ADR-0007 (VGA text mode wasn't
portable to VirtualBox's display path) and the git history around the
missing lowercase `e` glyph. Full evidence and test matrix:
`docs/development/v0.1-implementation-status.md`.

**v0.2 (memory + paging) implemented, boot/QEMU/VirtualBox verification
still pending** — the physical frame allocator itself has real, executed
test evidence (24/24 host-run unit tests, including a genuine bug found
and fixed — see ADR-0008), but the full kernel boot with the new memmap
request has the same "no toolchain in this sandbox" gap v0.1 had before
your machine confirmed it. See
`docs/development/v0.2-implementation-status.md`.

## Implementation file map
- `kernel/arch/x86_64/boot/entry.asm` — `_start`, hands off to `kernel_main`
- `kernel/arch/x86_64/cpu/halt.asm` — `arch_halt_forever`
- `kernel/arch/x86_64/linker.ld` — higher-half layout, entry `_start`,
  `.limine_requests` section, RX/R/RW `PHDRS` split (ADR-0007)
- `kernel/core/kernel_main.c` — init sequence, base revision tag,
  framebuffer request, memmap request (v0.2), calls `memory_init()`
- `kernel/drivers/vga_console.{c,h}` — Limine framebuffer console
  (ADR-0007; filename kept for continuity, content is no longer
  0xB8000-based)
- `kernel/drivers/serial.{c,h}` — polling COM1 UART, plus shared
  `serial_write_hex64`/`serial_write_dec64` diagnostic helpers (promoted
  from a private copy in `vga_console.c` when `kernel/mm/memory.c` needed
  them too — v0.2)
- `kernel/mm/pmm.{c,h}` — bitmap physical frame allocator (ADR-0008),
  deliberately hardware-independent so it's host-testable
  (`tests/kernel/test_pmm.c`)
- `kernel/mm/memory.{c,h}` — v0.2 init orchestration: parses the memmap,
  calls `pmm_init()`, documents (does not replace) the existing
  Limine-provided paging
- `kernel/include/kernel.h`, `kernel/include/limine.h` — shared decls;
  `limine.h` is a hand-derived minimal subset in this sandbox mirror —
  the real repo vendors the official header

## Scope of this document
Covers v0.1 (bootable minimal kernel) and v0.2 (physical memory manager,
built on top of it without replacing paging). Scheduling, syscalls,
filesystem, and everything above that remain out of scope — those get
their own architecture docs when their milestone starts.

## Target platform
- **CPU architecture:** x86_64 only. No multi-arch abstraction layer yet —
  premature for a kernel that doesn't do anything architecture-independent.
- **Firmware:** BIOS boot path for v0.1, tested through Limine. Limine also
  supports UEFI, so the migration later is a boot-config change, not a
  bootloader change.
- **Execution mode:** kernel runs entirely in 64-bit long mode. There is no
  supported 32-bit protected-mode phase of kernel code — Limine hands control
  to the kernel already in long mode with paging enabled.

## Boot chain
```
Firmware (BIOS)
  → Limine (stage 1/2, BIOS boot path)
  → Limine boot protocol handoff (long mode, paging already enabled,
     boot info struct in memory)
  → kernel entry stub (arch/x86_64/boot)
  → arch-specific CPU init (GDT/IDT stubs as strictly required, no more)
  → kernel_main() (kernel/core)
  → console init (VGA text + serial)
  → "BUDDY KERNEL v0.1 / Boot successful."
  → safe halt loop (interrupts disabled, hlt)
```

## Memory model (v0.1 baseline + v0.2 additions)
- Kernel is a static ELF64 binary, linked at a fixed virtual address in the
  higher half (per Limine's default higher-half kernel convention).
- Page tables are still whatever Limine constructs to satisfy long-mode
  entry — v0.2 deliberately does not replace them (ADR-0008's "paging is
  explicitly untouched" consequence; `kernel/mm/memory.c`'s
  `paging_init()` documents this rather than building new page tables).
- **v0.2 adds a physical frame allocator** (`kernel/mm/pmm.c`, ADR-0008):
  a static bitmap in `.bss` tracking physical addresses `0x0`-`4GiB`,
  populated from Limine's memory map, handing out/reclaiming individual
  4K frames via `physical_page_alloc()`/`physical_page_free()`. This is
  physical memory *tracking*, not virtual memory management — no new
  page-table entries are created when a frame is allocated; the returned
  address is only a valid pointer today because it falls inside Limine's
  existing identity map.
- No kernel heap. Any storage the kernel needs (console state, the frame
  bitmap itself, etc.) is static/BSS.
- **Correction to the original spec (carried over from v0.1):** x86_64
  long mode architecturally *requires* paging to be enabled — there is no
  "avoid paging" option on this CPU architecture. What v0.1 avoided, and
  v0.2 still avoids, is a *virtual* memory manager: no kernel-authored
  page tables beyond whatever the boot protocol strictly requires.

## Console
Two independent output paths, both initialized before the success message:
1. **Limine framebuffer console** (ADR-0007) — reads actual
   address/width/height/pitch/bpp from Limine's framebuffer response
   rather than assuming a fixed physical layout; renders a scaled 8x8
   bitmap font. Replaced the original direct-0xB8000 approach after
   VirtualBox testing showed it wasn't reliably portable across firmware.
2. **Serial (COM1), polling driver** — the debug-friendly channel, readable
   from both QEMU (`-serial stdio`) and VirtualBox (COM1 → host pipe/file).

Neither is a general terminal subsystem — no scrollback, no input, no
formatting beyond writing a fixed string.

## Explicit non-goals (v0.2 and earlier)
Virtual memory management (page-table authoring), kernel heap, scheduler,
processes, threads, syscalls, IPC, filesystem, networking, drivers beyond
console/serial, userspace, Python runtime, Buddy Intelligence, RAG, Buddy
Terminal, desktop, Buddy Platform integration. **Physical** memory
management (frame allocation) is no longer a non-goal as of v0.2 — see
ADR-0008. These are tracked in `docs/roadmap/roadmap.md` and are out of
scope until their milestone.

## Security posture at this stage
v0.1 has no capability system, policy engine, or sandboxing — there is
nothing yet for those to protect. The invariant that **AI-generated intent
is never itself authorization** is a standing architectural rule for the
whole project (see ADR index) and gets enforced starting when the capability
system exists (roadmap v0.8), not before.
