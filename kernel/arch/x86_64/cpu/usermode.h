/*
 * kernel/arch/x86_64/cpu/usermode.h
 *
 * v0.4 F-C: the first controlled transition to CPL 3 (ring 3) and back.
 *
 * This is the kernel/userspace boundary's execution half. F-A gave us the
 * DPL-3 user code/data descriptors and a TSS whose RSP0 the CPU switches to
 * on a ring 3 -> ring 0 crossing; F-B gave us a VMM that can author USER page
 * mappings. F-C uses both to actually reach ring 3, run a few user-mode
 * instructions on a USER-mapped stack, and return to ring 0 cleanly.
 *
 * SCOPE (deliberately minimal, honest):
 *   - ring3_enter() drops to CPL 3 via iretq; the excursion runs with IF=0 so
 *     no timer tick can preempt it (the demo's `sti` comes later) — the whole
 *     thing is deterministic, and the ONLY interrupt that fires is the
 *     deliberate `int 0x80` doorway.
 *   - The way BACK to ring 0 is a single software interrupt (int 0x80) whose
 *     gate is DPL 3 so ring 3 is allowed to invoke it. In F-C its handler
 *     (ring3_return) does NOT interpret a syscall number — it unconditionally
 *     returns control to the kernel. That is the SEED of F-D: F-D generalizes
 *     this exact vector into a real syscall dispatcher (rax = number, args in
 *     registers, sys_write / sys_exit). F-C proves the CPU mechanics; F-D adds
 *     the ABI. This is a root-cause progression, not throwaway scaffolding.
 *
 * NOT host-testable: unlike the GDT descriptor encoders (F-A) and the VMM
 * address math (F-B), F-C is essentially all privileged hardware mechanism
 * (iretq to CPL 3, the TSS RSP0 stack switch, a DPL-3 gate). There is no new
 * pure arithmetic to unit-test, so this stage adds no host test rather than a
 * vacuous one; it is proven only by a real QEMU boot via ring3_selftest(),
 * exactly like gdt_flush.asm's privileged sequence.
 */

#ifndef BUDDY_USERMODE_H
#define BUDDY_USERMODE_H

#include <stdint.h>

/*
 * User virtual-address layout for the F-C excursion. Low-canonical addresses,
 * deliberately in the LOWER half (where user code conventionally lives) and
 * asserted-unmapped before use, so mapping them into the live PML4 cannot
 * disturb Limine's higher-half kernel/HHDM mappings or F-B's slot-510 test VA.
 * Two 4 KiB pages: one for the copied user stub, one for its stack.
 */
#define RING3_STUB_VA     0x0000000000400000ULL
#define RING3_STACK_VA    0x0000000000401000ULL
#define RING3_STACK_TOP   (RING3_STACK_VA + 0x1000ULL) /* stacks grow down */

/* Value the user stub pushes onto its own USER stack, so the kernel can read
 * it back afterwards and prove ring 3 executed a real memory write. */
#define RING3_SENTINEL    0xB0DDF00DULL

/* The DPL-3 software-interrupt vector used as the ring 3 -> ring 0 doorway
 * (and, from F-D on, the syscall entry point). */
#define RING3_DOORWAY_VECTOR 0x80

/*
 * Filled in by ring3_return (the int 0x80 handler) from the interrupt frame
 * the CPU ITSELF pushed on the ring 3 -> ring 0 crossing. Because the CPU —
 * not user code — records these, a CS whose low two bits are 3 is unfakeable
 * proof the `int 0x80` was executed at CPL 3, i.e. that we genuinely reached
 * ring 3. ring3_rsp is the user RSP at the moment of the int (after the stub's
 * push), so *(uint64_t *)ring3_rsp is the sentinel the stub wrote.
 */
struct ring3_report {
    uint64_t ring3_cs;   /* CPU-pushed CS  (expect user code sel | RPL 3) */
    uint64_t ring3_rsp;  /* CPU-pushed RSP (points at the pushed sentinel) */
    uint64_t ring3_ss;   /* CPU-pushed SS  (expect user data sel | RPL 3) */
};

/*
 * Enter ring 3 at entry_va with the given user stack top and user CS/SS
 * selectors (each already OR'd with RPL 3 by the caller — C stays the single
 * source of truth for selector values, never the asm). Saves a resume context
 * first; when the user code executes `int 0x80`, ring3_return restores that
 * context and this function RETURNS to its caller (a setjmp/longjmp pair
 * across the ring boundary). *report is written before the return.
 *
 * Single-shot / non-reentrant by design (one static resume slot): F-C performs
 * exactly one excursion with interrupts masked. Per-thread kernel stacks and a
 * reentrant syscall entry are F-D/F-E concerns.
 */
void ring3_enter(uint64_t entry_va, uint64_t user_stack_top,
                 uint64_t user_cs, uint64_t user_ss,
                 struct ring3_report *report);

/* The int 0x80 doorway handler (kernel/arch/x86_64/cpu/ring3_switch.asm).
 * Installed at RING3_DOORWAY_VECTOR with a DPL-3 gate by idt_init(). */
void ring3_return(void);

/* Runtime acceptance self-test: maps two USER pages, copies the user stub,
 * enters ring 3, and verifies the round trip. Emits serial evidence. Must run
 * AFTER idt_init() (needs the doorway gate live) and while interrupts are
 * masked. Proven only by a real QEMU boot. */
void ring3_selftest(void);

/* User stub machine code, defined in ring3_switch.asm. Position- and
 * address-independent, so the kernel copies these bytes into RING3_STUB_VA and
 * iretqs there. */
extern const uint8_t ring3_user_stub[];
extern const uint8_t ring3_user_stub_end[];

#endif /* BUDDY_USERMODE_H */
