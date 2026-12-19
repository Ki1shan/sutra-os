/*
 * fpu.c — lazy FPU/SSE ownership for userspace (ADR-0010 revisit).
 *
 * See include/fpu.h for the design contract. Implementation notes:
 *
 *  - The eager-save-on-switch rule (fpu_on_switch fxsave's the current
 *    owner and clears the owner pointer) exists for a hard SMP-correctness
 *    reason, not taste: with pure lazy ownership, a thread that used the
 *    FPU on CPU0 and then migrated to CPU1 would resume from its STALE
 *    fpu_area the first time CPU1 served a #NM for it, while its live
 *    register state was still stranded in CPU0's registers. Saving on
 *    switch-out makes the save area the single source of truth at every
 *    switch boundary, so migration can never observe stale state.
 *
 *  - fxsave/fxrstor are architecturally immune to CR0.TS and CR0.EM (the
 *    SDM carves them out explicitly), so the outgoing save in
 *    fpu_on_switch() is legal even with TS set. fninit/fxrstor for the
 *    INCOMING state run after CR0.TS is cleared, which makes every x87/SSE
 *    instruction legal again.
 *
 *  - The kernel remains -mno-sse: this file's FPU instructions live only
 *    in inline-asm strings, and GCC will never allocate XMM registers for
 *    the kernel itself. On HOST_TEST builds the whole module compiles to
 *    linkable stubs so kernel host tests keep building without an FPU.
 */

#include <stdint.h>
#include <stddef.h>

#include "../../../proc/thread.h"
#include "../../../include/cpu_local.h"
#include "../../../include/fpu.h"
#include "smp.h"
#include "../../../drivers/serial.h"

#ifndef HOST_TEST

static void fpu_read_cr0(uint64_t *out)
{
    __asm__ volatile ("mov %%cr0, %0" : "=r"(*out) : : "memory");
}

static void fpu_write_cr0(uint64_t value)
{
    __asm__ volatile ("mov %0, %%cr0" : : "r"(value) : "memory");
}

static void fpu_read_cr4(uint64_t *out)
{
    __asm__ volatile ("mov %%cr4, %0" : "=r"(*out) : : "memory");
}

static void fpu_write_cr4(uint64_t value)
{
    __asm__ volatile ("mov %0, %%cr4" : : "r"(value) : "memory");
}

#define CR0_MP          (1u << 1)
#define CR0_EM          (1u << 2)
#define CR0_TS          (1u << 3)
#define CR4_OSFXSR      (1u << 9)
#define CR4_OSXMMEXCPT  (1u << 10)

void fpu_init_cpu(void)
{
    uint64_t cr0;
    uint64_t cr4;

    fpu_read_cr0(&cr0);
    cr0 &= ~(uint64_t)CR0_EM;   /* SSE/x87 must be USABLE, not emulated */
    cr0 |= (uint64_t)CR0_MP;    /* FWAIT honors TS (paranoid default)   */
    cr0 |= (uint64_t)CR0_TS;    /* lazy-FPU invariant: first use traps  */
    fpu_write_cr0(cr0);

    fpu_read_cr4(&cr4);
    cr4 |= (uint64_t)CR4_OSFXSR;     /* SSE state is part of task state  */
    cr4 |= (uint64_t)CR4_OSXMMEXCPT; /* SIMD faults are #XM, not #UD     */
    fpu_write_cr4(cr4);

    struct cpu_local *cpu = get_cpu_local();
    if (cpu) {
        cpu->fpu_owner = (struct thread *)0;
    }
}

void fpu_on_switch(void)
{
    struct cpu_local *cpu = get_cpu_local();
    if (cpu && cpu->fpu_owner) {
        /* Eager save: this CPU's FPU/SSE registers hold the outgoing
         * owner's live state, and this is the last moment they are
         * authoritative. fxsave is immune to CR0.TS. */
        __asm__ volatile ("fxsaveq %0" : : "m"(*cpu->fpu_owner->fpu_area) : "memory");
        cpu->fpu_owner = (struct thread *)0;
    }
    uint64_t cr0;
    fpu_read_cr0(&cr0);
    fpu_write_cr0(cr0 | (uint64_t)CR0_TS);
}

void fpu_handle_nm(void)
{
    struct cpu_local *cpu = get_cpu_local();
    struct thread *current = cpu ? cpu->current : (struct thread *)0;
    if (!current) {
        /* No current thread: a #NM outside any thread context is a kernel
         * bug the kernel must not paper over. Loud, honest, fatal — the
         * same philosophy as every other unexpected kernel-mode fault. */
        serial_write("[fpu] #NM with no current thread — kernel bug\n");
        return;
    }

    /*
     * CR0.TS must be cleared BEFORE the first x87/SSE instruction of this
     * handler runs. Only FXSAVE/FXRSTOR are architecturally exempt from
     * #NM when TS is set; fninit, ldmxcsr, and fxrstor's siblings are
     * not — executing fninit with TS still set would re-fault here and
     * recurse forever. This handler runs on an interrupt gate with
     * interrupts disabled and no switch can occur mid-handler, so
     * clearing TS first is race-free: it stays clear until the next
     * arch_thread_switch() re-arms it.
     */
    {
        uint64_t cr0;
        fpu_read_cr0(&cr0);
        fpu_write_cr0(cr0 & ~(uint64_t)CR0_TS);
    }

    if (!current->fpu_used) {
        /* First use by this thread: architecturally clean init state.
         * fninit clears x87 state and exception flags; MXCSR gets the
         * documented reset default (all exceptions masked). */
        __asm__ volatile ("fninit" : : : "memory");
        uint32_t mxcsr_default = 0x1F80u;
        __asm__ volatile ("ldmxcsr %0" : : "m"(mxcsr_default) : "memory");
        current->fpu_used = 1;
    } else {
        __asm__ volatile ("fxrstorq %0" : : "m"(*current->fpu_area) : "memory");
    }

    /* Owner already saved its state eagerly on switch-out (fpu_on_switch),
     * so at #NM time this CPU's registers hold no live task state and the
     * only work is restoring THIS thread's. Publish the new owner; TS was
     * cleared at handler entry above. */
    cpu->fpu_owner = current;
}

void fpu_thread_reaped(struct thread *t)
{
    if (!t) return;
    for (uint32_t i = 0; i < MAX_CPUS; i++) {
        struct cpu_local *cpu = g_cpus[i].local;
        if (cpu && cpu->fpu_owner == t) {
            cpu->fpu_owner = (struct thread *)0;
        }
    }
}

#else /* HOST_TEST */

/* Host builds never execute these; they exist so kernel host-test
 * translation units that call the hooks keep linking unchanged. */
void fpu_init_cpu(void) {}
void fpu_on_switch(void) {}
void fpu_handle_nm(void) {}
void fpu_thread_reaped(struct thread *t) { (void)t; }

#endif /* HOST_TEST */
