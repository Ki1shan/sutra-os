/*
 * kernel/arch/x86_64/mm/vmm.c
 *
 * v0.4 F-B: hardware half of the virtual memory manager. See vmm.h for
 * scope and the reasoning. The pure address-math / PTE-format helpers this
 * uses are in vmm.h and are host-tested; the page-table walking, CR3 read,
 * and invlpg here are proven only by a real QEMU boot (vmm_selftest()).
 */

#include "vmm.h"
#include "../../../mm/pmm.h"
#include "../../../drivers/serial.h"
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

static uint64_t *g_pml4_virt; /* dereferenceable pointer to the active PML4 */
static uint64_t  g_pml4_phys;

/* One-shot demand-fault expectation for the self-test (page-aligned;
 * 0 = nothing expected, so every real fault stays fatal). */
static volatile uint64_t g_expected_fault_page;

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
            return NULL; /* large page here: not a sub-table (4 KiB only) */
        }
        return table_virt(entry);
    }

    if (!create) {
        return NULL;
    }

    void *frame = physical_page_alloc();
    if (frame == NULL) {
        return NULL; /* PMM exhausted */
    }
    uint64_t phys = (uint64_t)(uintptr_t)frame;

    uint64_t *nt = (uint64_t *)pmm_phys_to_virt(phys);
    zero_frame(nt);

    table[index] = vmm_make_entry(phys, inter_flags | VMM_PRESENT);
    return nt;
}

void vmm_init(void)
{
    g_pml4_phys = read_cr3() & VMM_ADDR_MASK;
    g_pml4_virt = (uint64_t *)pmm_phys_to_virt(g_pml4_phys);
    g_expected_fault_page = 0;

    serial_write("[vmm] adopting active address space: CR3 PML4 phys=");
    serial_write_hex64(g_pml4_phys);
    serial_write(", HHDM alias=");
    serial_write_hex64((uint64_t)(uintptr_t)g_pml4_virt);
    serial_write("\n");
}

int vmm_map(uint64_t virt, uint64_t phys, uint64_t flags)
{
    /*
     * Intermediate tables must be present+writable, and must also carry
     * USER whenever the leaf is a user page — otherwise the CPU denies a
     * ring-3 access even though the leaf PTE permits it. OR-in the leaf's
     * USER bit so the whole path down agrees.
     */
    uint64_t inter = VMM_WRITE | (flags & VMM_USER);

    uint64_t *pdpt = next_table(g_pml4_virt, vmm_pml4_index(virt), 1, inter);
    if (pdpt == NULL) return 0;
    uint64_t *pd = next_table(pdpt, vmm_pdpt_index(virt), 1, inter);
    if (pd == NULL) return 0;
    uint64_t *pt = next_table(pd, vmm_pd_index(virt), 1, inter);
    if (pt == NULL) return 0;

    pt[vmm_pt_index(virt)] = vmm_make_entry(phys, flags | VMM_PRESENT);
    invlpg(virt);
    return 1;
}

int vmm_unmap(uint64_t virt)
{
    uint64_t *pdpt = next_table(g_pml4_virt, vmm_pml4_index(virt), 0, 0);
    if (pdpt == NULL) return 0;
    uint64_t *pd = next_table(pdpt, vmm_pdpt_index(virt), 0, 0);
    if (pd == NULL) return 0;
    uint64_t *pt = next_table(pd, vmm_pd_index(virt), 0, 0);
    if (pt == NULL) return 0;

    uint64_t idx = vmm_pt_index(virt);
    if (!(pt[idx] & VMM_PRESENT)) {
        return 0;
    }
    pt[idx] = 0;
    invlpg(virt);
    return 1;
}

uint64_t vmm_translate(uint64_t virt)
{
    uint64_t *pdpt = next_table(g_pml4_virt, vmm_pml4_index(virt), 0, 0);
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
static uint64_t leaf_entry(uint64_t va)
{
    uint64_t *pdpt = next_table(g_pml4_virt, vmm_pml4_index(va), 0, 0);
    if (pdpt == NULL) return 0;
    uint64_t *pd = next_table(pdpt, vmm_pdpt_index(va), 0, 0);
    if (pd == NULL) return 0;
    uint64_t *pt = next_table(pd, vmm_pd_index(va), 0, 0);
    if (pt == NULL) return 0;
    return pt[vmm_pt_index(va)];
}

int vmm_range_user_accessible(uint64_t va, uint64_t len)
{
    uint64_t first, last;
    int r = user_range_pages(va, len, &first, &last);
    if (r == 0) return 1; /* empty range: vacuously accessible (checks nothing) */
    if (r < 0)  return 0; /* address-space wrap: never wholly valid */

    for (uint64_t page = first; ; page += VMM_PAGE_SIZE) {
        uint64_t e = leaf_entry(page);
        /* Must be BOTH present and user. A present-but-supervisor page (the
         * kernel image, HHDM, Limine identity map) fails here — that is the
         * whole point: a ring-3 pointer may only name ring-3 memory. */
        if (!((e & VMM_PRESENT) && (e & VMM_USER))) {
            return 0;
        }
        if (page == last) break;
    }
    return 1;
}

int vmm_service_page_fault(uint64_t fault_addr, uint64_t error_code)
{
    (void)error_code;

    uint64_t page = fault_addr & ~0xFFFULL;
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

    if (!vmm_map(page, phys, VMM_PRESENT | VMM_WRITE)) {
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
    if (g_pml4_virt[vmm_pml4_index(VMM_TEST_VA)] & VMM_PRESENT) {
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

    if (!vmm_map(VMM_TEST_VA, p1, VMM_PRESENT | VMM_WRITE)) {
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

    uint64_t tr = vmm_translate(VMM_TEST_VA);
    serial_write("[vmm] phase1: translate -> ");
    serial_write_hex64(tr);
    serial_write(tr == p1 ? " (MATCH)\n" : " (MISMATCH: FAIL)\n");

    int unmapped = vmm_unmap(VMM_TEST_VA);
    uint64_t tr_after = vmm_translate(VMM_TEST_VA);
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
    uint64_t p2 = vmm_translate(VMM_TEST_VA);
    if (p2 != VMM_NOT_MAPPED) {
        vmm_unmap(VMM_TEST_VA);
        physical_page_free((void *)(uintptr_t)p2);
    }

    serial_write("[vmm] self-test complete: map/translate/unmap + on-demand "
                 "#PF recovery all exercised against the live address space\n");
}
