/*
 * kernel/arch/x86_64/cpu/idt.h
 *
 * v0.3 Stage E: PERMANENT interrupt infrastructure — built for its real
 * purpose (supporting the timer interrupt that Stage F's preemption
 * needs), not diagnostic/forensic. See ADR history: an earlier,
 * explicitly temporary IDT existed during v0.2's SSE investigation and
 * was deleted in full once its diagnostic job was done (ADR-0011) —
 * this is a new, intentionally minimal, permanent replacement, not a
 * revival of that one. Anyone tempted to add per-vector diagnostic
 * verbosity here should re-read ADR-0011 first.
 *
 * Scope, deliberately minimal:
 *   - All 32 CPU exception vectors (0-31): on any exception, print one
 *     fixed line to serial and halt. No recovery — v0.3 has no concept
 *     of "handle and continue" for a real fault, and pretending
 *     otherwise would be worse than an honest halt.
 *   - One hardware IRQ: the timer (PIC-remapped to vector 32), for
 *     Stage F's preemption. v0.3 unmasked no other IRQs — unmasking
 *     hardware this kernel can't yet handle is a correctness/safety
 *     concern, not just unnecessary code.
 *
 * v0.5 G-B evolution: idt_install_irq_handler() below lets a DEVICE DRIVER
 * install its own IRQ gate at runtime (keyboard IRQ1 is the first consumer;
 * ATA/NIC later). The IDT stays free of device knowledge (rule 6) — it only
 * provides the generic install mechanism; the driver owns its vector and
 * decides when to install and unmask (pic.h's standing safety rule: install
 * the handler before unmasking the line).
 */

#ifndef BUDDY_IDT_H
#define BUDDY_IDT_H

#include <stdint.h>

void idt_init(void);

/*
 * v0.8 SMP: load the (already-built, shared) IDT into THIS CPU's IDTR.
 * APs call this instead of idt_init(): the descriptor table is global and
 * built once by the BSP, but IDTR is per-CPU register state that every CPU has
 * to set for itself. Re-running idt_init() on an AP would rewrite every live
 * gate while the BSP is dispatching through them.
 */
void idt_load(void);

/*
 * Install a hardware-IRQ handler at the PIC-remapped vector for `irq`
 * (0-15 -> vector 0x20+irq, matching pic_remap_and_mask()'s remap and the
 * timer's IRQ0 -> vector 32). The handler is installed behind a DPL-0 64-bit
 * interrupt gate at the current kernel CS: IF is cleared on entry (no nested
 * same-line IRQ) and ring 3 cannot invoke it via `int`. `handler` must be a
 * function carrying GCC's __attribute__((interrupt)) (or hand-written asm with
 * an iretq epilogue), exactly like idt_init()'s own gates. Writing the gate
 * after `lidt` takes effect immediately (the CPU reads the table per interrupt);
 * install with the line still masked so no IRQ can hit a half-written gate.
 */
void idt_install_irq_handler(uint8_t irq, void *handler);

#endif /* BUDDY_IDT_H */
