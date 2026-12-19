/*
 * fpu.h — FPU/SSE ownership tracking for userspace (ADR-0010 revisit).
 *
 * The kernel itself is still built with -mno-sse -mno-mmx -mno-80387: no
 * compiler-generated kernel code ever touches an SSE or x87 register. What
 * changed for Phase 3 is USERSPACE: user ELFs are now built with SSE2
 * enabled, so the kernel must make the architectural FPU/SSE state per-task
 * or two processes would silently observe each other's XMM registers.
 *
 * Design: LAZY FPU (the classic approach, and the smallest possible change
 * to this kernel's verified switch paths):
 *
 *   1. fpu_init_cpu() runs once per CPU (BSP in kernel_main, each AP in
 *      ap_main). It sets CR0.MP=1, CR0.EM=0, CR4.OSFXSR=1,
 *      CR4.OSXMMEXCPT=1 — making x87/SSE usable at all — and leaves
 *      CR0.TS=1, so the FIRST SSE instruction any thread executes traps.
 *
 *   2. Every context switch calls fpu_on_switch() (from arch_thread_switch,
 *      which is the single funnel for both the cooperative paths and the
 *      timer preemption path). That just sets CR0.TS: two instructions, no
 *      data movement. A task that never uses the FPU therefore pays nothing
 *      but that one CR0 store per switch.
 *
 *   3. The #NM (Device Not Available, vector 7) handler — previously a
 *      halt-and-panic stub — is now the lazy restore point. When the
 *      faulting thread's first SSE/x87 instruction fires:
 *        a. fxsave the PREVIOUS owner's live state into ITS fpu_area
 *           (fxsave/fxrstor are architecturally immune to CR0.TS, so this
 *           runs with TS still set),
 *        b. clear CR0.TS, then restore the CURRENT thread's state: fxrstor
 *           from its fpu_area if it used the FPU before, otherwise fninit +
 *           a default MXCSR (0x1F80) for a first use,
 *        c. record this CPU's owner as the current thread and resume via
 *           the normal iretq — the CPU re-executes the faulting instruction
 *           against the now-valid state.
 *
 *   Per-CPU ownership: `cpu_local.fpu_owner` (appended at the end of the
 *   struct, per its own comment rule) names the thread whose FPU state is
 *   live in THIS CPU's registers. SMP-safe by construction: the handler
 *   runs with interrupts disabled (interrupt gate) and only ever touches
 *   its own CPU's owner field and the two threads' save areas.
 *
 *   Reaping: a user thread's `struct thread` lives in a PMM page that
 *   process_teardown() frees. If a reaped thread were still a CPU's
 *   fpu_owner, the next #NM would fxsave into freed memory. So teardown
 *   calls fpu_thread_reaped(t) BEFORE freeing the page, which clears any
 *   matching per-CPU owner pointer (the thread is guaranteed off-CPU by
 *   the reaper's contract).
 */

#ifndef BUDDY_FPU_H
#define BUDDY_FPU_H

#include <stdint.h>

struct thread; /* forward declaration — see proc/thread.h */

/* 512 bytes: the FXSAVE/FXRSTOR area in 64-bit mode (x87 state + MXCSR +
 * XMM0..15). Must be 16-byte aligned; the storage lives in struct thread
 * (thread.h) with that alignment. */
#define FPU_AREA_QWORDS 64u

/*
 * Per-CPU bring-up. Call exactly once per CPU before any thread runs:
 * BSP from kernel_main, each AP from ap_main. Sets the control registers
 * and leaves CR0.TS set (lazy-FPU invariant: the state in the registers
 * after init is anonymous until the first #NM establishes an owner).
 */
void fpu_init_cpu(void);

/* Called on EVERY context switch (arch_thread_switch). Sets CR0.TS so the
 * incoming thread's first FPU/SSE use traps into the lazy restore. */
void fpu_on_switch(void);

/* The #NM (vector 7) body. Saves the outgoing owner's state (if any),
 * restores the current thread's state, publishes the new owner, clears
 * CR0.TS, and returns — the interrupt gate's iretq resumes the faulting
 * instruction. Never panics: a legitimate userspace FPU user must always
 * resume. */
void fpu_handle_nm(void);

/* Teardown hook: called before a thread's struct page is freed so a stale
 * per-CPU fpu_owner pointer can never name freed memory. */
void fpu_thread_reaped(struct thread *t);

#endif /* BUDDY_FPU_H */
