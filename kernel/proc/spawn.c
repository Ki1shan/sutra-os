#include "process.h"
#include "thread.h"
#include "scheduler.h"
#include "elf.h"
#include "../arch/x86_64/mm/vmm.h"
#include "../include/fpu.h"
#include "../mm/pmm.h"
#include <stddef.h>

extern void serial_write(const char*);

int process_spawn(struct process *p, const char *path, struct scheduler *s)
{
    process_init(p, path);
    
    p->cr3 = vmm_new_address_space();
    if (!p->cr3) {
        serial_write("SPAWN FAIL 1\n"); return -1;
    }
    
    uint64_t entry = elf_load(p, path);
    if (!entry) {
        serial_write("SPAWN FAIL 2\n");
        vmm_destroy_address_space(p->cr3);
        p->cr3 = 0;
        return -1;
    }
    
    uint64_t stack_top = 0x00007FFFFFFFF000ULL;
    uint64_t flags = VMM_USER | VMM_PRESENT | VMM_WRITE | VMM_NX;
    /* 256 KiB eagerly-mapped user stack. The old 8 KiB (2 pages) faulted the
     * moment any real call chain ran — the AI service's inference/tokenizer path
     * has legitimately deep frames. The stack does not demand-grow (the fault
     * handler only backs the BSS demand window), so it must be sized up front. */
    for (int i = 0; i < 64; i++) {
        uint64_t va = stack_top - (i + 1) * 4096;
        void *frame = physical_page_alloc();
        if (!frame) { 
            serial_write("SPAWN FAIL 3\n"); 
            vmm_destroy_address_space(p->cr3);
            p->cr3 = 0;
            return -1; 
        }
        
        uint8_t *vframe = (uint8_t*)pmm_phys_to_virt((uint64_t)(uintptr_t)frame);
        for(int j=0; j<4096; j++) vframe[j] = 0;
        
        uint64_t *pml4 = (uint64_t *)pmm_phys_to_virt(p->cr3);
        if (vmm_map(pml4, va, (uint64_t)(uintptr_t)frame, flags) == 0) {
            /* OOM building an intermediate page table: free the frame we just
             * allocated (it is not reachable from the page tables, so teardown
             * cannot reclaim it) and abort — a stack with a hole is unusable. */
            serial_write("SPAWN FAIL 3b\n");
            physical_page_free(frame);
            vmm_destroy_address_space(p->cr3);
            p->cr3 = 0;
            return -1;
        }
    }
    
    /* physical_page_alloc() returns physical 0 on OOM, but pmm_phys_to_virt(0)
     * is the (non-null) HHDM base — null-check the PHYSICAL result before
     * translating, or the OOM guard below aliases frame 0 and writes into it. */
    void *t_phys = physical_page_alloc();
    if (!t_phys) {
        serial_write("SPAWN FAIL 4\n");
        vmm_destroy_address_space(p->cr3);
        p->cr3 = 0;
        return -1;
    }
    struct thread *t = (struct thread *)pmm_phys_to_virt((uint64_t)(uintptr_t)t_phys);
    if (!t) {
        serial_write("SPAWN FAIL 4\n");
        vmm_destroy_address_space(p->cr3);
        p->cr3 = 0;
        return -1;
    }
    
    if (!thread_create(t, p)) {
        physical_page_free((void *)(uintptr_t)pmm_virt_to_phys(t));
        serial_write("SPAWN FAIL 5\n"); 
        vmm_destroy_address_space(p->cr3);
        p->cr3 = 0;
        return -1;
    }
    
    t->user_entry = entry;
    t->user_stack = stack_top;
    
    thread_prepare_user_entry(t);

    scheduler_enqueue(s, t);

    return 0;
}

/*
 * The exact inverse of process_spawn(): reclaim every physical page this process
 * owns. The reaper (sys_wait) calls it once the process has exited, so every
 * owned thread is TERMINATED and off-CPU, and the caller runs in a DIFFERENT
 * address space on a DIFFERENT kernel stack — so nothing freed here is live.
 *
 * process_remove_thread() is deliberately a no-op (process.c), so a terminated
 * thread stays linked in p->threads exactly so this walk can find it. For each
 * owned thread we free (a) its kernel stack, via thread_destroy(), and (b) the
 * physical page holding the thread struct itself, which process_spawn()
 * allocated at line "struct thread *t = pmm_phys_to_virt(physical_page_alloc())".
 * Then vmm_destroy_address_space() frees the ELF pages, the two user-stack pages,
 * every user-half page table, and the PML4 — leaving the shared kernel higher
 * half untouched. The process-struct page itself is freed by the caller
 * (sys_wait/reap_process), which owns that allocation.
 *
 * Safe to call once per process; idempotent-friendly (a NULL p or an already
 * cleared cr3/threads is a no-op), matching the PMM's tolerant contract.
 */
void process_teardown(struct process *p)
{
    if (!p) return;

    struct thread *t = p->threads;
    while (t) {
        struct thread *next = t->proc_next; /* save before t's page is freed */
        thread_destroy(t);                  /* frees t->stack_base (its kernel stack) */
        /*
         * Phase 3: before the thread-struct page is freed, clear any
         * per-CPU fpu_owner pointer that still names it — otherwise the
         * next #NM would fxsave into freed PMM memory. The reaper's own
         * contract guarantees the thread is off-CPU (not running), so the
         * clear cannot race a live owner pointer on the thread's own CPU.
         */
        fpu_thread_reaped(t);
        physical_page_free((void *)(uintptr_t)pmm_virt_to_phys(t)); /* the thread-struct page */
        t = next;
    }
    p->threads = NULL;
    p->thread_count = 0;

    if (p->cr3) {
        vmm_destroy_address_space(p->cr3);
        p->cr3 = 0;
    }
}
