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

/*
 * v0.4 F-D: pure page-span math for validating a ring-3-supplied buffer
 * [va, va+len). Splitting this out from the table walk (below) keeps the
 * arithmetic — the part with the off-by-one and overflow traps — host-testable
 * in isolation (tests/kernel/test_vmm.c), exactly like the index helpers above.
 *
 * Returns:
 *    1  and sets *first_page / *last_page to the inclusive 4 KiB page range the
 *       buffer touches (both floored to a page boundary), when there is at
 *       least one byte to check;
 *    0  when len == 0 (an empty buffer touches no pages — trivially valid, and
 *       the caller must NOT then dereference anything);
 *   -1  when va + len overflows the 64-bit address space (a wrapped range can
 *       never be wholly valid, so the caller must reject it outright).
 *
 * last_page is computed from (va + len - 1), so a range ending exactly on a
 * page boundary does not spuriously include the next page.
 */
static inline int user_range_pages(uint64_t va, uint64_t len,
                                   uint64_t *first_page, uint64_t *last_page)
{
    if (len == 0) {
        return 0;
    }
    if (va + len < va) { /* unsigned wraparound: end address overflowed */
        return -1;
    }
    *first_page = va & ~0xFFFULL;
    *last_page  = (va + len - 1) & ~0xFFFULL;
    return 1;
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

/*
 * v0.4 F-D: is every byte of [va, va+len) in a PRESENT *and* USER 4 KiB page?
 * This is the kernel's guard on a ring-3-supplied syscall pointer: a page that
 * is present but supervisor-only (USER bit clear — e.g. the kernel image, the
 * HHDM, or Limine's low identity map) is REJECTED, so a user pointer can never
 * trick the kernel into reading kernel memory. Returns 1 if the whole range is
 * user-accessible (and vacuously for len==0), 0 otherwise — an address-space
 * wrap, or any unmapped / huge / supervisor page in the span. Read-only intent
 * for F-D; a write-permission (VMM_WRITE) variant is deferred until a syscall
 * needs to write user memory. */
int vmm_range_user_accessible(uint64_t va, uint64_t len);

/* Runtime acceptance check: exercises map/write/read/translate/unmap and a
 * real on-demand #PF recovery, emitting serial evidence. Runs once at boot,
 * before the preemption demo. */
void vmm_selftest(void);

#endif /* BUDDY_VMM_H */
