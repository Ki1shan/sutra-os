/*
 * kernel/arch/x86_64/cpu/usermode.h
 *
 * v0.4 F-C -> F-D -> F-F: the kernel/userspace boundary's execution half.
 *
 * F-A gave us the DPL-3 user code/data descriptors and a TSS whose RSP0 the CPU
 * switches to on a ring 3 -> ring 0 crossing; F-B gave us a VMM that can author
 * USER page mappings; F-C used both to reach ring 3, run user-mode instructions
 * on a USER-mapped stack, and return cleanly via an int 0x80 whose handler just
 * longjmp'd back. F-D keeps that exact transition but puts a real syscall ABI
 * behind the int 0x80 (see syscall.h): the ring-3 program now does sys_write
 * then sys_exit rather than merely pushing a sentinel and returning.
 *
 * This file declares the C driver + entry primitive. The syscall ABI itself
 * (numbers, dispatcher, the user program bytes) lives in syscall.h; the
 * privileged transition mechanism lives in ring3_switch.asm.
 *
 * SCOPE (deliberately minimal, honest):
 *   - ring3_enter() drops to CPL 3 via iretq; the excursion runs with IF=0 so
 *     no timer tick can preempt it — deterministic, and the only interrupts
 *     that fire are the program's own `int 0x80` syscalls.
 *   - The way BACK to ring 0 is a syscall (sys_exit) through the DPL-3 int 0x80
 *     gate; a sys_write earlier in the program returns to ring 3 normally. Both
 *     go through syscall_entry (ring3_switch.asm) / syscall_dispatch.
 *   - Single-shot / non-reentrant (one static resume slot, interrupts masked).
 *     Per-thread kernel stacks and a reentrant syscall path are F-E/F-F work.
 *
 * NOT host-testable: this is privileged hardware mechanism (iretq to CPL 3, the
 * TSS RSP0 switch, a DPL-3 gate), proven only by a real QEMU boot via
 * usermode_selftest(). The one genuinely pure, host-testable piece F-D adds —
 * the user-buffer page-range arithmetic — lives in vmm.h (user_range_pages)
 * and is unit-tested in tests/kernel/test_vmm.c, so F-D adds a REAL host test,
 * not a vacuous one.
 */

#ifndef BUDDY_USERMODE_H
#define BUDDY_USERMODE_H

#include <stdint.h>

/*
 * User virtual-address layout for the excursion. Low-canonical addresses,
 * deliberately in the LOWER half (where user code conventionally lives) and
 * asserted-unmapped before use, so mapping them into the live PML4 cannot
 * disturb Limine's higher-half kernel/HHDM mappings or F-B's slot-510 test VA.
 * Two 4 KiB pages: one for the copied user program, one for its stack.
 */
#define RING3_STUB_VA     0x0000000000400000ULL
#define RING3_STACK_VA    0x0000000000401000ULL
#define RING3_STACK_TOP   (RING3_STACK_VA + 0x1000ULL) /* stacks grow down */

/*
 * Enter ring 3 at entry_va with the given user stack top and user CS/SS
 * selectors (each already OR'd with RPL 3 by the caller — C stays the single
 * source of truth for selector values, never the asm). Saves a resume context
 * first; when the user program executes sys_exit, syscall_entry's TERMINATE
 * path restores that context and this function RETURNS to its caller (a
 * setjmp/longjmp pair across the ring boundary). A sys_write before the exit
 * returns to ring 3 via iretq and does NOT unwind this call.
 *
 * Single-shot / non-reentrant by design (one static resume slot): F-D performs
 * exactly one excursion with interrupts masked.
 */
void ring3_enter(uint64_t entry_va, uint64_t user_stack_top,
                 uint64_t user_cs, uint64_t user_ss);

/*
 * Runtime acceptance self-test (F-D): maps two USER pages, copies the ring-3
 * user program (syscall_user_prog), enters ring 3, and verifies — from the
 * dispatcher's recorded state — that sys_write emitted its message and sys_exit
 * terminated the excursion with an exit code equal to the byte count sys_write
 * returned. Emits serial evidence. Must run AFTER idt_init() (needs the DPL-3
 * syscall gate live) and while interrupts are masked. Proven only by a real
 * QEMU boot.
 */
void usermode_selftest(void);

/*
 * Runtime acceptance self-test (F-F): the kernel/user separation boundary.
 * Runs FOUR deliberately-illegal ring-3 payloads in sequence — a read of
 * supervisor-only kernel memory, an instruction fetch from the NX user stack,
 * a write to the W^X-sealed (read-only) user code page, and a write to
 * supervisor-only kernel memory. Each must provoke a controlled #PF that the
 * vector-14 handler classifies and contains (terminating the faulting
 * "process" via ring3_terminate_from_fault) while the kernel keeps running —
 * the core F-F guarantee that a bad userspace program cannot crash or halt the
 * kernel. Asserts, for each, that the fault was taken, that CR2 is exactly the
 * poked address, that the #PF error-code bits are the right kind (read/write/
 * fetch, present-protection, user-mode), and that sys_exit was NOT reached.
 * Emits serial evidence. Must run AFTER usermode_selftest() (same live syscall
 * gate + W^X install path) and while interrupts are masked. Proven only by a
 * real QEMU boot.
 */
void usermode_separation_selftest(void);

#endif /* BUDDY_USERMODE_H */
