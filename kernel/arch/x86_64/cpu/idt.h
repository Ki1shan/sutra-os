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
 *     Stage F's preemption. No other IRQs (keyboard, etc.) are
 *     unmasked — v0.3 has no use for them, and unmasking hardware this
 *     kernel can't yet handle is a correctness/safety concern, not
 *     just unnecessary code.
 */

#ifndef BUDDY_IDT_H
#define BUDDY_IDT_H

void idt_init(void);

#endif /* BUDDY_IDT_H */
