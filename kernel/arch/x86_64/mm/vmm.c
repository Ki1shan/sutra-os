/*
 * kernel/arch/x86_64/mm/vmm.c
 *
 * v0.4 F-B: hardware half of the virtual memory manager. See vmm.h for
 * scope and the reasoning. The pure address-math / PTE-format helpers this
 * uses are in vmm.h and are host-tested; the page-table walking, CR3 read,
 * and invlpg here are proven only by a real QEMU boot (vmm_selftest()).
 */

#include "vmm.h"
#include "../../../include/spinlock.h"
#include "../../../mm/pmm.h"
#include "../../../drivers/serial.h"
#include "../../../proc/thread.h"
#include "../../../proc/process.h"
#include "../../../include/cpu_local.h" /* v0.8 SMP: the active address space is PER-CPU */
#include "../../../include/fpu.h"       /* Phase 3: lazy FPU on every switch */
#include "../cpu/gdt.h"
#include <stdint.h>
#include <stddef.h>

#define VMM_ENTRIES 512 /* entries per 4 KiB table */

/*
 * Self-test target: a fresh, unused higher-half canonical address. Its PML4
 * index (510) is distinct from Limine's HHDM (256) and kernel (511) slots,
 * so building 4 KiB tables under it cannot disturb a live mapping. The
 * self-test additionally asserts PML4[510] is empty before touching it.
 */
#define VMM_TEST_VA       0xFFFFFF0000000000ULL
#define VMM_TEST_SENTINEL 0xBADC0FFEE0DDF00DULL

/*
 * v0.8 SMP: THE KERNEL/BOOT address space — the template, not "the active
 * one". Before SMP these two variables tried to be both, and
 * vmm_switch_address_space() overwrote them on every CR3 load. With two CPUs
 * running two different processes there is no such thing as "the" active PML4:
 * vmm_get_active_pml4_virt() would hand CPU A a pointer to CPU B's page
 * tables, so a mapping request would be authored into the wrong process's
 * address space. The live address space is per-CPU state (cpu_local
 * ->active_cr3 / ->active_pml4_virt); these stay pinned to the boot PML4 and
 * are only ever read.
 *
 * That also makes vmm_new_address_space()'s kernel-half clone correct BY
 * CONSTRUCTION rather than by transitivity: it copies from the kernel
 * template instead of from whichever address space happened to be loaded.
 */
static uint64_t *g_kernel_pml4_virt; /* dereferenceable pointer to the KERNEL PML4 */
static uint64_t  g_kernel_pml4_phys;

/* One-shot demand-fault expectation for the self-test (page-aligned;
 * 0 = nothing expected, so every real fault stays fatal). */
static volatile uint64_t g_expected_fault_page;
static spinlock_t vmm_lock = {0};


static inline uint64_t read_cr3(void)
{
    uint64_t v;
    __asm__ volatile ("mov %%cr3, %0" : "=r"(v));
    return v;
}

static inline void invlpg(uint64_t va)
{
    __asm__ volatile ("invlpg (%0)" : : "r"(va) : "memory");
}

/* ---- v0.4 F-F: NX enable (EFER.NXE) ------------------------------------ */
#define IA32_EFER_MSR 0xC0000080U
#define IA32_EFER_NXE (1ULL << 11)

static inline uint64_t read_msr(uint32_t msr)
{
    uint32_t lo, hi;
    __asm__ volatile ("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((uint64_t)hi << 32) | lo;
}

static inline void write_msr(uint32_t msr, uint64_t value)
{
    __asm__ volatile ("wrmsr"
                      : : "c"(msr), "a"((uint32_t)value), "d"((uint32_t)(value >> 32)));
}

/* True iff the CPU advertises the NX/XD bit (CPUID.80000001h:EDX[20]). Every
 * x86_64 part — and QEMU's TCG core — sets it, but probe rather than assume:
 * writing EFER.NXE on a part without NX would #GP, and F-F must not fault at
 * boot on hypothetical hardware. */
static int cpu_supports_nx(void)
{
    uint32_t eax, ebx, ecx, edx;
    __asm__ volatile ("cpuid"
                      : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                      : "a"(0x80000000U));
    if (eax < 0x80000001U) {
        return 0; /* extended leaf 0x80000001 not available */
    }
    __asm__ volatile ("cpuid"
                      : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                      : "a"(0x80000001U));
    return (edx >> 20) & 1U;
}

int g_nx_enabled = 0;
void vmm_enable_nx(void)
{
    if (!cpu_supports_nx()) {
        serial_write("[vmm] NX not supported by CPUID — EFER.NXE left clear "
                     "(W^X exec-protection will be inert)\n");
        return;
    }

    uint64_t efer = read_msr(IA32_EFER_MSR);
    serial_write("[vmm] EFER before NX-enable = ");
    serial_write_hex64(efer);
    if (efer & IA32_EFER_NXE) {
        serial_write(" (NXE already set)\n");
        g_nx_enabled = 1;
        return;
    }

    write_msr(IA32_EFER_MSR, efer | IA32_EFER_NXE);
    uint64_t after = read_msr(IA32_EFER_MSR);
    serial_write(", after = ");
    serial_write_hex64(after);
    if (after & IA32_EFER_NXE) {
        serial_write(" (NXE enabled — PTE bit 63 is now live)\n");
        g_nx_enabled = 1;
    } else {
        serial_write(" (FAILED to set NXE)\n");
    }
}

/*
 * Zero a freshly-allocated 4 KiB frame (a new page table, or a demand page).
 * The PMM does not zero frames on allocation, so we must — a page table with
 * garbage in it would have random PRESENT bits pointing at random frames.
 *
 * Written through a VOLATILE pointer deliberately: at -O2, GCC's
 * loop-distribute-patterns pass would otherwise lower a plain `p[i]=0` loop
 * into a call to memset(), which this freestanding kernel does not provide
 * and does not link (see gdt.c's BSS note — static state is zeroed by living
 * in .bss, precisely to avoid needing a runtime memset). Volatile stores are
 * never coalesced into that library call, keeping the VMM self-contained.
 * 512 stores, executed only when a table/page is first allocated — not hot.
 */
static inline void zero_frame(uint64_t *frame_virt)
{
    volatile uint64_t *p = (volatile uint64_t *)frame_virt;
    for (int i = 0; i < VMM_ENTRIES; i++) {
        p[i] = 0;
    }
}

/* Dereferenceable pointer to the table frame a table entry points at. */
static uint64_t *table_virt(uint64_t entry)
{
    return (uint64_t *)pmm_phys_to_virt(vmm_entry_phys(entry));
}

/*
 * Return the next-level table below table[index], as a dereferenceable
 * pointer. If the entry is absent and create!=0, allocate+zero a new table
 * frame and install it with inter_flags. Returns NULL if absent and not
 * creating, on PMM exhaustion, or if the entry is a huge page (PS=1) —
 * F-B never descends huge pages (vmm.h scope note).
 */
static uint64_t *next_table(uint64_t *table, uint64_t index, int create,
                            uint64_t inter_flags)
{
    uint64_t entry = table[index];

    if (entry & VMM_PRESENT) {
        if (entry & VMM_HUGE) {
            extern void serial_write(const char*); serial_write("VMM_HUGE!!\n");
            return NULL; /* large page here: not a sub-table (4 KiB only) */
        }
        return table_virt(entry);
    }

    if (!create) {
        return NULL;
    }

    void *frame = physical_page_alloc();
    if (frame == NULL) {
        extern void serial_write(const char *);
        serial_write("NEXT_TABLE_PMM_NULL\n");
        return NULL; /* PMM exhausted */
    }
    uint64_t phys = (uint64_t)(uintptr_t)frame;

    uint64_t *nt = (uint64_t *)pmm_phys_to_virt(phys);
    zero_frame(nt);

    table[index] = vmm_make_entry(phys, inter_flags | VMM_PRESENT);
    return nt;
}

uint64_t vmm_new_address_space(void)
{
    void *frame = physical_page_alloc();
    if (frame == NULL) return 0;
    uint64_t phys = (uint64_t)(uintptr_t)frame;
    uint64_t *pml4 = (uint64_t *)pmm_phys_to_virt(phys);
    zero_frame(pml4);
    
    /* Copy the kernel half (indices 256 to 511) from the KERNEL PML4 — see
     * the g_kernel_pml4_virt comment. The shared higher half is what keeps
     * every kernel stack mapped across a mid-interrupt CR3 switch, which is
     * the property the whole SMP scheduler stands on. */
    for (int i = 256; i < 512; i++) {
        pml4[i] = g_kernel_pml4_virt[i];
    }
    return phys;
}

void vmm_destroy_address_space(uint64_t pml4_phys)
{
    if (pml4_phys == 0) return;
    uint64_t *pml4 = (uint64_t *)pmm_phys_to_virt(pml4_phys);
    
    for (int i = 0; i < 256; i++) {
        if (pml4[i] & VMM_PRESENT) {
            uint64_t *pdpt = table_virt(pml4[i]);
            for (int j = 0; j < 512; j++) {
                if (pdpt[j] & VMM_PRESENT) {
                    uint64_t *pd = table_virt(pdpt[j]);
                    for (int k = 0; k < 512; k++) {
                        if (pd[k] & VMM_PRESENT) {
                            uint64_t *pt = table_virt(pd[k]);
                            for (int m = 0; m < 512; m++) {
                                if (pt[m] & VMM_PRESENT) {
                                    /* A VMM_SHARED leaf (SHM region / mapped
                                     * framebuffer) is not owned here: free only the
                                     * page table that referenced it, never the frame
                                     * itself — freeing it would double-free a frame
                                     * another address space still maps, or hand
                                     * device MMIO to the PMM. */
                                    if (pt[m] & VMM_SHARED) continue;
                                    physical_page_free((void *)(uintptr_t)vmm_entry_phys(pt[m]));
                                }
                            }
                            physical_page_free((void *)(uintptr_t)vmm_entry_phys(pd[k]));
                        }
                    }
                    physical_page_free((void *)(uintptr_t)vmm_entry_phys(pdpt[j]));
                }
            }
            physical_page_free((void *)(uintptr_t)vmm_entry_phys(pml4[i]));
        }
    }
    physical_page_free((void *)(uintptr_t)pml4_phys);
}

void vmm_switch_address_space(uint64_t pml4_phys)
{
    /* v0.8 SMP: record what THIS CPU just loaded, in this CPU's own slot. */
    struct cpu_local *cpu = get_cpu_local();
    if (cpu) {
        cpu->active_cr3 = pml4_phys;
        cpu->active_pml4_virt = (uint64_t *)pmm_phys_to_virt(pml4_phys);
    }
    __asm__ volatile ("mov %0, %%cr3" : : "r"(pml4_phys) : "memory");
}

uint64_t *vmm_get_active_pml4_virt(void)
{
    /* The address space live in the CALLING CPU's CR3. The kernel PML4 is the
     * fallback for the early-boot window before cpu_local exists (where it is
     * also the truth, since CR3 still holds the boot PML4). */
    struct cpu_local *cpu = get_cpu_local();
    if (cpu && cpu->active_pml4_virt) {
        return cpu->active_pml4_virt;
    }
    return g_kernel_pml4_virt;
}

/*
 * v0.8 SMP: publish the address space this CPU booted into. Must run on each
 * AP before anything calls vmm_get_active_pml4_virt() on it (lapic_init,
 * ioapic_init, sys_mmap_fb, vmm_service_page_fault, ...) — otherwise an AP
 * would fall back to the kernel template while its CR3 pointed elsewhere.
 */
void vmm_cpu_init(void)
{
    struct cpu_local *cpu = get_cpu_local();
    if (cpu == NULL) {
        return;
    }
    cpu->active_cr3 = read_cr3() & VMM_ADDR_MASK;
    cpu->active_pml4_virt = (uint64_t *)pmm_phys_to_virt(cpu->active_cr3);
}

void arch_thread_switch(struct thread *next)
{
    /*
     * Phase 3 (ADR-0010 revisit): every switch path funnels through here,
     * so this is the one place lazy-FPU bookkeeping belongs. If this CPU's
     * FPU/SSE registers still hold a task's state, save it into that
     * task's fpu_area NOW — while it is unambiguously the live state —
     * and clear the ownership. The next FPU instruction from any thread
     * then traps #NM and restores from the areas, which are guaranteed
     * current. See include/fpu.h.
     */
    fpu_on_switch();

    if (next && next->owner) {
        /* Compare against THIS CPU's CR3. Against a global, CPU B switching
         * to process P would leave CPU A believing it had also switched, and
         * A would then skip a CR3 load it genuinely needed — running P's
         * thread on Q's page tables. */
        struct cpu_local *cpu = get_cpu_local();
        uint64_t active = cpu ? cpu->active_cr3 : g_kernel_pml4_phys;
        if (next->owner->cr3 != 0 && next->owner->cr3 != active) {
            vmm_switch_address_space(next->owner->cr3);
        }

        uint64_t stack_top = (uint64_t)(uintptr_t)next->stack_base + next->stack_size;
        stack_top &= ~0xFULL;
        tss_set_rsp0(stack_top);
    }
}
void vmm_init(void)
{
    g_kernel_pml4_phys = read_cr3() & VMM_ADDR_MASK;
    g_kernel_pml4_virt = (uint64_t *)pmm_phys_to_virt(g_kernel_pml4_phys);
    g_expected_fault_page = 0;

    /* The BSP is running in exactly this address space right now. */
    vmm_cpu_init();

    serial_write("[vmm] adopting active address space: CR3 PML4 phys=");
    serial_write_hex64(g_kernel_pml4_phys);
    serial_write(", HHDM alias=");
    serial_write_hex64((uint64_t)(uintptr_t)g_kernel_pml4_virt);
    serial_write("\n");

    /* v0.4 F-F: turn on NX enforcement before any NX mapping is authored. Safe
     * here because every entry Limine set up has bit 63 clear, so this changes
     * the executability of nothing currently mapped. */
    vmm_enable_nx();
}

int vmm_map(uint64_t *pml4_virt, uint64_t virt, uint64_t phys, uint64_t flags)
{
    uint64_t lock_flags = spin_lock_irqsave(&vmm_lock);
    uint64_t inter = VMM_WRITE | (flags & VMM_USER);

    uint64_t *pdpt = next_table(pml4_virt, vmm_pml4_index(virt), 1, inter);
    if (pdpt == NULL) { spin_unlock_irqrestore(&vmm_lock, lock_flags); return 0; }
    uint64_t *pd = next_table(pdpt, vmm_pdpt_index(virt), 1, inter);
    if (pd == NULL) { spin_unlock_irqrestore(&vmm_lock, lock_flags); return 0; }
    uint64_t *pt = next_table(pd, vmm_pd_index(virt), 1, inter);
    if (pt == NULL) { spin_unlock_irqrestore(&vmm_lock, lock_flags); return 0; }

    if (!g_nx_enabled) flags &= ~VMM_NX;
    pt[vmm_pt_index(virt)] = vmm_make_entry(phys, flags | VMM_PRESENT);
    invlpg(virt);
    spin_unlock_irqrestore(&vmm_lock, lock_flags);
    return 1;
}

int vmm_unmap(uint64_t *pml4_virt, uint64_t virt)
{
    uint64_t lock_flags = spin_lock_irqsave(&vmm_lock);
    uint64_t *pdpt = next_table(pml4_virt, vmm_pml4_index(virt), 0, 0);
    if (pdpt == NULL) { spin_unlock_irqrestore(&vmm_lock, lock_flags); return 0; }
    uint64_t *pd = next_table(pdpt, vmm_pdpt_index(virt), 0, 0);
    if (pd == NULL) { spin_unlock_irqrestore(&vmm_lock, lock_flags); return 0; }
    uint64_t *pt = next_table(pd, vmm_pd_index(virt), 0, 0);
    if (pt == NULL) { spin_unlock_irqrestore(&vmm_lock, lock_flags); return 0; }

    uint64_t idx = vmm_pt_index(virt);
    if (!(pt[idx] & VMM_PRESENT)) {
        spin_unlock_irqrestore(&vmm_lock, lock_flags);
        return 0;
    }
    pt[idx] = 0;
    invlpg(virt);
    spin_unlock_irqrestore(&vmm_lock, lock_flags);
    return 1;
}

/*
 * v0.4 F-F: re-permission an already-mapped page in place (W^X support). Same
 * non-creating walk as vmm_unmap(); rewrites only the leaf's flags, preserving
 * the physical frame it already points at. Returns 0 (walk failed / not present)
 * without touching anything, so a caller can distinguish "re-protected" from
 * "there was nothing mapped to protect".
 */
int vmm_protect(uint64_t *pml4_virt, uint64_t virt, uint64_t flags)
{
    uint64_t lock_flags = spin_lock_irqsave(&vmm_lock);
    uint64_t *pdpt = next_table(pml4_virt, vmm_pml4_index(virt), 0, 0);
    if (pdpt == NULL) { spin_unlock_irqrestore(&vmm_lock, lock_flags); return 0; }
    uint64_t *pd = next_table(pdpt, vmm_pdpt_index(virt), 0, 0);
    if (pd == NULL) { spin_unlock_irqrestore(&vmm_lock, lock_flags); return 0; }
    uint64_t *pt = next_table(pd, vmm_pd_index(virt), 0, 0);
    if (pt == NULL) { spin_unlock_irqrestore(&vmm_lock, lock_flags); return 0; }

    uint64_t idx = vmm_pt_index(virt);
    uint64_t entry = pt[idx];
    if (!(entry & VMM_PRESENT)) {
        spin_unlock_irqrestore(&vmm_lock, lock_flags);
        return 0; /* nothing mapped here to re-permission */
    }

    pt[idx] = vmm_make_entry(vmm_entry_phys(entry), flags | VMM_PRESENT);
    invlpg(virt);
    spin_unlock_irqrestore(&vmm_lock, lock_flags);
    return 1;
}

uint64_t vmm_translate(uint64_t *pml4_virt, uint64_t virt)
{
    uint64_t *pdpt = next_table(pml4_virt, vmm_pml4_index(virt), 0, 0);
    if (pdpt == NULL) return VMM_NOT_MAPPED;
    uint64_t *pd = next_table(pdpt, vmm_pdpt_index(virt), 0, 0);
    if (pd == NULL) return VMM_NOT_MAPPED;
    uint64_t *pt = next_table(pd, vmm_pd_index(virt), 0, 0);
    if (pt == NULL) return VMM_NOT_MAPPED;

    uint64_t entry = pt[vmm_pt_index(virt)];
    if (!(entry & VMM_PRESENT)) {
        return VMM_NOT_MAPPED;
    }
    return vmm_entry_phys(entry) + vmm_page_offset(virt);
}

/*
 * Return the leaf PT entry for va (raw, flags included), or 0 if any level is
 * absent or a huge page. Same non-creating walk as vmm_translate(), but hands
 * back the entry itself rather than just the physical address — the caller
 * needs the flag bits (PRESENT/USER), not only the frame. 0 is an
 * unambiguous "no usable leaf": a real present entry always has bit 0 set.
 */
static uint64_t leaf_entry(uint64_t *pml4_virt, uint64_t va)
{
    uint64_t *pdpt = next_table(pml4_virt, vmm_pml4_index(va), 0, 0);
    if (pdpt == NULL) return 0;
    uint64_t *pd = next_table(pdpt, vmm_pdpt_index(va), 0, 0);
    if (pd == NULL) return 0;
    uint64_t *pt = next_table(pd, vmm_pd_index(va), 0, 0);
    if (pt == NULL) return 0;
    return pt[vmm_pt_index(va)];
}

/*
 * Shared core of the ring-3 range guards: is EVERY 4 KiB page touched by
 * [va, va+len) a leaf that satisfies `required`? Uses the pure user_range_pages()
 * span math (host-tested) for the loop bounds and the pure vmm_leaf_ok()
 * predicate (host-tested) for the per-page decision — this function is only the
 * QEMU-proven table walk that connects them.
 *
 * Concurrency note (F-F scope): validate-then-copy is not atomic. That is
 * sound here because every user-copy in F-F runs in the single-shot,
 * interrupts-masked excursion window (no other context can remap a page between
 * this check and the caller's copy). A preemptive/SMP world will need
 * per-access fault trapping instead — deferred with the rest of the reentrant
 * syscall path.
 */
/*
 * v0.8 desktop: back a single demand-paged BSS page NOW if `page` is inside the
 * current process's [demand_lo, demand_hi) window. Returns 1 if the page is (now)
 * mapped, 0 otherwise. Shared by the page-fault path (a real touch) AND the
 * uaccess range check (copy_to/from_user validates the page tables before touching
 * a byte and cannot fault, so an untouched demand page would spuriously EFAULT
 * unless we pre-fault it here). Idempotent: a page already present is left alone.
 */
static int vmm_demand_fill_current(uint64_t page)
{
    struct cpu_local *cl = get_cpu_local();
    struct thread *t = cl ? cl->current : NULL;
    struct process *proc = t ? t->owner : NULL;
    if (!proc || proc->demand_hi == 0 ||
        page < proc->demand_lo || page >= proc->demand_hi) {
        return 0;
    }
    /*
     * Check-then-map must be one step: two threads of the same process can fault
     * on the same untouched page from different CPUs, and the loser must find the
     * winner's frame rather than map a second zero page over data already written.
     * ponytail: one global lock for all demand fills; per-process if first-touch
     * contention ever shows up in a profile.
     */
    static spinlock_t demand_lock = {0};
    uint64_t lock_flags = spin_lock_irqsave(&demand_lock);
    int ok = 1;
    if (!vmm_leaf_ok(leaf_entry(vmm_get_active_pml4_virt(), page), VMM_PRESENT)) {
        void *frame = physical_page_alloc();
        if (frame == NULL) {
            ok = 0;
        } else {
            uint64_t phys = (uint64_t)(uintptr_t)frame;
            zero_frame((uint64_t *)pmm_phys_to_virt(phys));
            if (!vmm_map(vmm_get_active_pml4_virt(), page, phys,
                         VMM_PRESENT | VMM_USER | VMM_WRITE | VMM_NX)) {
                physical_page_free(frame);
                ok = 0;
            }
        }
    }
    spin_unlock_irqrestore(&demand_lock, lock_flags);
    return ok;
}

static int range_all_leaves_ok(uint64_t va, uint64_t len, uint64_t required)
{
    uint64_t first, last;
    int rc = user_range_pages(va, len, &first, &last);
    if (rc <= 0) {
        return rc == 0 ? 1 : 0;
    }

    for (uint64_t page = first; page <= last; page += VMM_PAGE_SIZE) {
        /* leaf_entry() yields 0 for an absent/huge page, which satisfies no
         * non-zero mask. */
        if (!vmm_leaf_ok(leaf_entry(vmm_get_active_pml4_virt(), page), required)) {
            /* An untouched demand-paged BSS page is not PRESENT yet; back it now
             * (it satisfies USER|WRITE, so re-checking passes) before failing. */
            if (!vmm_demand_fill_current(page) ||
                !vmm_leaf_ok(leaf_entry(vmm_get_active_pml4_virt(), page), required)) {
                return 0;
            }
        }
        if (page == last) {
            break;
        }
    }
    return 1;
}

int vmm_range_user_accessible(uint64_t va, uint64_t len)
{
    /* PRESENT|USER: a present-but-supervisor page (the kernel image, HHDM,
     * Limine identity map) fails here — the whole point: a ring-3 pointer may
     * only name ring-3 memory. */
    return range_all_leaves_ok(va, len, VMM_PRESENT | VMM_USER);
}

int vmm_range_user_writable(uint64_t va, uint64_t len)
{
    /* PRESENT|USER|WRITE: additionally rejects a read-only user page, so
     * copy_to_user() cannot write through a W^X-sealed (read-only) page. */
    return range_all_leaves_ok(va, len, VMM_PRESENT | VMM_USER | VMM_WRITE);
}

int vmm_service_page_fault(uint64_t fault_addr, uint64_t error_code)
{
    (void)error_code;

    uint64_t page = fault_addr & ~0xFFFULL;

    /*
     * v0.8 desktop: demand-paged BSS. If the fault lands in the current process's
     * [demand_lo, demand_hi) window (recorded by elf_load for a writable segment's
     * pure-BSS tail), back it now with a zeroed user page. This is what lets the AI
     * service's ~591MB .bss load without OOM: frames are committed only as the
     * model actually touches them. A user demand page must be VMM_USER|VMM_WRITE
     * (the segment was PF_W); NX matches BSS never being executed.
     */
    if (vmm_demand_fill_current(page)) {
        return 1;
    }

    if (g_expected_fault_page == 0 || page != g_expected_fault_page) {
        return 0; /* not an address we know how to satisfy — stay fatal */
    }

    void *frame = physical_page_alloc();
    if (frame == NULL) {
        return 0; /* can't service; let the fault be reported */
    }
    uint64_t phys = (uint64_t)(uintptr_t)frame;

    /* Zero-fill the anonymous demand page (correct + makes the post-recovery
     * read deterministic). */
    zero_frame((uint64_t *)pmm_phys_to_virt(phys));

    if (!vmm_map(vmm_get_active_pml4_virt(), page, phys, VMM_PRESENT | VMM_WRITE)) {
        physical_page_free(frame);
        return 0;
    }

    g_expected_fault_page = 0; /* one-shot */
    return 1;
}

void vmm_selftest(void)
{
    serial_write("[vmm] self-test starting, target VA ");
    serial_write_hex64(VMM_TEST_VA);
    serial_write("\n");

    /* The target PML4 slot must be empty, or we'd risk building tables into
     * a region something else already owns. Check the entry directly rather
     * than via translate() (which can't distinguish "absent" from "huge"). */
    if (vmm_get_active_pml4_virt()[vmm_pml4_index(VMM_TEST_VA)] & VMM_PRESENT) {
        serial_write("[vmm] FAIL: target PML4 slot already present — aborting self-test\n");
        return;
    }

    /* ---- Phase 1: explicit map / write-through / read-back / unmap ---- */
    void *f1 = physical_page_alloc();
    if (f1 == NULL) {
        serial_write("[vmm] FAIL: PMM exhausted, no frame for phase 1\n");
        return;
    }
    uint64_t p1 = (uint64_t)(uintptr_t)f1;

    if (!vmm_map(vmm_get_active_pml4_virt(), VMM_TEST_VA, p1, VMM_PRESENT | VMM_WRITE)) {
        serial_write("[vmm] FAIL: vmm_map() returned 0 (PMM exhausted building tables)\n");
        physical_page_free(f1);
        return;
    }

    volatile uint64_t *tp = (volatile uint64_t *)VMM_TEST_VA;
    *tp = VMM_TEST_SENTINEL;
    uint64_t readback = *tp;
    serial_write("[vmm] phase1: mapped ");
    serial_write_hex64(p1);
    serial_write(" -> wrote/read sentinel ");
    serial_write_hex64(readback);
    serial_write(readback == VMM_TEST_SENTINEL
                 ? " (MATCH: the MMU walked our PTE)\n"
                 : " (MISMATCH: FAIL)\n");

    uint64_t tr = vmm_translate(vmm_get_active_pml4_virt(), VMM_TEST_VA);
    serial_write("[vmm] phase1: translate -> ");
    serial_write_hex64(tr);
    serial_write(tr == p1 ? " (MATCH)\n" : " (MISMATCH: FAIL)\n");

    int unmapped = vmm_unmap(vmm_get_active_pml4_virt(), VMM_TEST_VA);
    uint64_t tr_after = vmm_translate(vmm_get_active_pml4_virt(), VMM_TEST_VA);
    serial_write("[vmm] phase1: unmap ret=");
    serial_write_dec64((uint64_t)unmapped);
    serial_write(", translate-after-unmap ");
    serial_write(tr_after == VMM_NOT_MAPPED ? "= NOT_MAPPED (OK)\n"
                                            : "still mapped (FAIL)\n");
    physical_page_free(f1);

    /* ---- Phase 2: real #PF -> on-demand service -> retry -------------- */
    serial_write("[vmm] phase2: arming demand-service, then deliberately "
                 "touching the unmapped VA (expect a real #PF + CR2)\n");
    g_expected_fault_page = VMM_TEST_VA;

    volatile uint64_t v = *tp; /* faults; handler maps a zero frame + retries */

    serial_write("[vmm] phase2: resumed after serviced #PF; value from the "
                 "demand-mapped page = ");
    serial_write_hex64(v);
    serial_write(v == 0 ? " (zero-filled, OK)\n" : " (non-zero: FAIL)\n");

    /* Clean up the demand-mapped data frame (intermediate tables are left in
     * place — a fixed ~12 KiB of page-table structure for this slot; the
     * self-test runs once at boot). */
    uint64_t p2 = vmm_translate(vmm_get_active_pml4_virt(), VMM_TEST_VA);
    if (p2 != VMM_NOT_MAPPED) {
        vmm_unmap(vmm_get_active_pml4_virt(), VMM_TEST_VA);
        physical_page_free((void *)(uintptr_t)p2);
    }

    serial_write("[vmm] self-test complete: map/translate/unmap + on-demand "
                 "#PF recovery all exercised against the live address space\n");
}
