#ifndef BUDDY_CPU_LOCAL_H
#define BUDDY_CPU_LOCAL_H

#include <stdint.h>
#include "../proc/thread.h"

struct cpu_local {
    /* Offset 0x00: self pointer for easy gs-base loading */
    struct cpu_local *self;
    
    /* Offset 0x08: current thread */
    struct thread *current;
    
    /* Offset 0x10: this CPU's private idle thread. NEVER placed on the
     * shared ready queue — only its own CPU ever runs it, which is what
     * makes it safe for every CPU to have somewhere to go when the queue
     * is empty. Created by smp_start_scheduling(). */
    struct thread *idle;
    
    /* Offset 0x18: lapic id */
    uint32_t lapic_id;
    
    /* Offset 0x1C: processor id from acpi */
    uint32_t processor_id;
    
    /* Offset 0x20: syscall kernel stack */
    uint64_t kernel_stack;
    
    /* Offset 0x28: scratch space / user stack */
    uint64_t user_stack;

    /*
     * v0.8 SMP — APPENDED ONLY. Everything above has a documented byte
     * offset that assembly and the AP trampoline rely on (gs:0 is `self`);
     * inserting a field would silently move `current`, so new per-CPU state
     * goes at the end, always.
     */

    /* 0x30: &this CPU's OWN TSS.rsp0. Each CPU ltr's its own TSS
     * (gdt_init_ap), so the ring3 -> ring0 stack switch reads a different
     * TSS per CPU and tss_set_rsp0() must write THIS one. */
    uint64_t *tss_rsp0;

    /* 0x38 / 0x40: the address space actually live in THIS CPU's CR3.
     * Two CPUs run two different processes, so "the active PML4" is
     * per-CPU state, not a global. */
    uint64_t active_cr3;
    uint64_t *active_pml4_virt;

    /* 0x48: the thread this CPU switched AWAY from on the current tick,
     * handed to scheduler_finish_switch() once RSP has moved off that
     * thread's kernel stack. See sched_post_switch(). */
    struct thread *prev;

    /* 0x50 / 0x54: 1 on the boot CPU only, and this CPU's dense 0..n-1 index. */
    uint32_t is_bsp;
    uint32_t cpu_index;

    /* 0x58: the thread whose FPU/SSE state is live in THIS CPU's x87/XMM
     * registers (lazy FPU, include/fpu.h). NULL means the registers hold no
     * task's state — the next SSE instruction from any thread traps #NM and
     * establishes ownership. Appended per this struct's own comment rule:
     * offsets above 0x58 are referenced only by C code. */
    struct thread *fpu_owner;
} __attribute__((packed));

#ifdef HOST_TEST
extern struct cpu_local *mock_cpu_local;
static inline struct cpu_local *get_cpu_local(void) {
    return mock_cpu_local;
}
#else
static inline struct cpu_local *get_cpu_local(void) {
    struct cpu_local *cpu;
    __asm__ volatile("mov %%gs:0, %0" : "=r" (cpu));
    return cpu;
}
#endif

#endif
