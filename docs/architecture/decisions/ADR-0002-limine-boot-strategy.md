# ADR-0002: Boot Protocol — Limine

## Status
Accepted.

## Context
v0.1 needs to reach 64-bit kernel code with minimal hand-written low-level
bootstrap, per the project's stated philosophy of not spending the first
milestone on boot machinery. Two realistic options were evaluated:
Multiboot2 (via GRUB2) and the Limine boot protocol (via the Limine
bootloader).

## Decision
Use **Limine**.

## Rationale
- Limine's boot protocol hands control to the kernel already in **64-bit
  long mode with paging enabled**, in contrast to Multiboot2, which lands in
  32-bit protected mode and requires the kernel to hand-write its own
  PAE/long-mode transition and initial page tables before doing anything
  else. That transition code is exactly the kind of low-level yak-shaving
  the project spec says v0.1 should avoid.
- Limine supports BIOS and UEFI in a single bootloader, so choosing it now
  does not narrow the later UEFI path (ADR-0001) — it's a boot-config change,
  not a bootloader swap.
- Limine's boot protocol provides a memory map and boot info structure
  comparable in usefulness to Multiboot2's, which v0.2 (physical memory
  manager) will consume — so nothing downstream is lost by not using
  Multiboot2.
- No GRUB/`grub-mkrescue` dependency in the build; `xorriso` alone (driven by
  Limine's own installer) produces the bootable ISO.

## Consequences
- The kernel entry stub does **not** need to implement a protected-mode →
  long-mode transition. This meaningfully shrinks v0.1's actual code surface.
- The kernel adopts Limine's boot info structure format rather than
  Multiboot2's. If the project ever wants Multiboot-ecosystem compatibility
  (e.g. chainloading from a Multiboot-only loader), that would need a
  compatibility shim later — considered unlikely to matter and not a present
  cost.
- Limine is a younger project than GRUB2: less third-party prior art exists
  for obscure failure modes. Mitigated by Limine's own protocol
  documentation and bare-bones tutorial being actively maintained and
  commonly used as the current OSDev reference starting point.

## Alternatives considered
- **GRUB2 + Multiboot2:** rejected for v0.1 — most battle-tested option, but
  forces the kernel to own the 32→64-bit transition and page-table setup by
  hand as its first piece of work, and adds a GRUB build dependency. Not
  unreasonable if ecosystem compatibility mattered more than minimal v0.1
  scope; it doesn't here.
- **Custom bootloader:** rejected per spec — explicitly out of scope for
  v0.1.

## Open follow-up
Decide whether v0.1 console output uses Limine's framebuffer request (for a
graphics-mode console) or classic VGA text mode (0xB8000). Text mode is
simpler and sufficient for "boot successful" and is the default assumption
in `buddy-kernel-architecture.md`; framebuffer is worth revisiting once a
real console/GUI layer exists (well past v0.1).
