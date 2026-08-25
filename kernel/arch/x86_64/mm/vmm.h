/*
 * kernel/arch/x86_64/mm/vmm.h
 *
 * v0.4 F-B: kernel-authored virtual memory manager (x86_64 4-level paging).
 *
 * The PMM (kernel/mm/pmm.c) hands out physical frames; the VMM decides
 * where those frames appear in the virtual address space and with what
 * permissions. This is the layer a real OS needs before it can give a
 * ring-3 process its own address space (F-C), a syscall stack, or IPC
 * buffers.
 *
 * v0.4 F-B scope, deliberately bounded and honest:
 *   - Operates on the LIVE page tables (the PML4 in CR3 that Limine set up
 *     and the kernel currently runs on) — adding/removing 4 KiB mappings.
 *     It does NOT yet build fresh per-process address spaces (that is F-C).
 *   - 4 KiB pages only. Intermediate entries that are huge pages (PS=1,
 *     e.g. Limine's 2 MiB HHDM mappings) are NOT descended into — a walk
 *     that hits one reports "not mapped" rather than misreading a 2 MiB
 *     page frame as a sub-table pointer. Huge-page-aware walking is future
 *     work; F-B only ever maps/translates/unmaps VMM-owned 4 KiB regions.
 *   - NX is not used (EFER.NXE state not asserted here); flags stay within
 *     the low 12 descriptor bits.
 *
 * As with the GDT encoders, the pure address-math and PTE-format helpers
 * below are host-tested (tests/kernel/test_vmm.c). The parts that walk real
 * page tables / read CR3 / issue invlpg live in vmm.c and are proven only
 * by a real QEMU boot (vmm_selftest()).
 */

#ifndef BUDDY_VMM_H
#define BUDDY_VMM_H

#include <stdint.h>

/* PTE / table-entry flag bits (Intel SDM Vol.3, 4-level paging). */
#define VMM_PRESENT (1ULL << 0)
#define VMM_WRITE   (1ULL << 1)
#define VMM_USER    (1ULL << 2)
#define VMM_HUGE    (1ULL << 7) /* PS: this entry maps a large page, not a table */

#define VMM_PAGE_SIZE 4096ULL

/* Physical-address field of a page-table entry: bits [51:12]. */
#define VMM_ADDR_MASK 0x000FFFFFFFFFF000ULL

/* vmm_translate() sentinel for "no mapping" (never a real phys+offset:
 * the PMM only tracks < 4 GiB, so a real result is always far below ~0). */
#define VMM_NOT_MAPPED (~0ULL)

/* ---- pure helpers (host-tested) ---------------------------------------- */

static inline uint64_t vmm_pml4_index(uint64_t va) { return (va >> 39) & 0x1FFULL; }
static inline uint64_t vmm_pdpt_index(uint64_t va) { return (va >> 30) & 0x1FFULL; }
static inline uint64_t vmm_pd_index  (uint64_t va) { return (va >> 21) & 0x1FFULL; }
static inline uint64_t vmm_pt_index  (uint64_t va) { return (va >> 12) & 0x1FFULL; }
static inline uint64_t vmm_page_offset(uint64_t va) { return va & 0xFFFULL; }

/* Physical frame base held in a table/page entry. */
static inline uint64_t vmm_entry_phys(uint64_t entry) { return entry & VMM_ADDR_MASK; }

/* Compose an entry from a physical frame base + flag bits (low 12). */
static inline uint64_t vmm_make_entry(uint64_t phys, uint64_t flags)
{
    return (phys & VMM_ADDR_MASK) | (flags & 0xFFFULL);
}

/* ---- hardware-touching API (QEMU-proven) ------------------------------- */

/* Adopt the currently-active PML4 (from CR3), resolved through the HHDM. */
void vmm_init(void);

/* Map / unmap / translate a single 4 KiB page in the active address space.
 *   vmm_map:       returns 1 on success, 0 if the PMM is exhausted.
 *   vmm_unmap:     returns 1 if a present mapping was cleared, else 0.
 *   vmm_translate: returns the physical address, or VMM_NOT_MAPPED. */
int      vmm_map(uint64_t virt, uint64_t phys, uint64_t flags);
int      vmm_unmap(uint64_t virt);
uint64_t vmm_translate(uint64_t virt);

/* Page-fault service hook, called by the vector-14 handler (idt.c). Returns
 * 1 if the fault was serviced (a mapping was installed; retry the faulting
 * instruction), 0 if not (the caller then reports and halts). In F-B this
 * services exactly one armed self-test address on demand; every other fault
 * returns 0 and stays fatal. */
int vmm_service_page_fault(uint64_t fault_addr, uint64_t error_code);

/* Runtime acceptance check: exercises map/write/read/translate/unmap and a
 * real on-demand #PF recovery, emitting serial evidence. Runs once at boot,
 * before the preemption demo. */
void vmm_selftest(void);

#endif /* BUDDY_VMM_H */
