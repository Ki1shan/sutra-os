/*
 * tests/kernel/test_vmm.c
 *
 * Host test for v0.4 F-B VMM address-math and PTE-format helpers (vmm.h).
 * Like the GDT encoders, these are pure arithmetic and run identically on
 * the host and in the kernel — which is exactly what makes them worth
 * pinning down here. The hardware side (page-table walking, CR3 read,
 * invlpg, the demand-fault path in vmm.c) is NOT host-testable and is proven
 * only by a real QEMU boot via vmm_selftest(); this suite does not pretend
 * otherwise.
 *
 * What is checked:
 *   1. Index extraction (PML4/PDPT/PD/PT/offset) for known virtual addresses,
 *      including the self-test VA 0xFFFFFF0000000000 (must yield PML4 index
 *      510) and an all-ones VA (every index 511), plus a hand-built address
 *      with four DISTINCT indices so a wrong shift/mask can't hide behind a
 *      symmetric input.
 *   2. vmm_make_entry / vmm_entry_phys round-trip: the physical frame base
 *      survives, flags occupy only the low 12 bits, a sub-page-aligned phys
 *      is masked to its page boundary, and a physical address ABOVE 4 GiB
 *      still round-trips (the helper's [51:12] mask must be full-width even
 *      though the PMM itself tracks < 4 GiB).
 *   3. Flag bit constants sit where the CPU expects them.
 */

#include <stdio.h>
#include <stdint.h>

#include "../../kernel/arch/x86_64/mm/vmm.h"

static int failures = 0;
static int checks   = 0;

#define CHECK(cond, msg)                                                   \
    do {                                                                   \
        checks++;                                                          \
        if (cond) {                                                        \
            printf("  ok   %s\n", (msg));                                  \
        } else {                                                           \
            printf("  FAIL %s\n", (msg));                                  \
            failures++;                                                    \
        }                                                                  \
    } while (0)

int main(void)
{
    printf("test_vmm: VMM address-math and PTE-format helpers\n");

    /* --- 1a. the self-test target VA --------------------------------- */
    /* 0xFFFFFF0000000000: top 24 bits set, low 40 clear. The only non-zero
     * index is PML4 = 510 — deliberately distinct from Limine's HHDM slot
     * (256) and the kernel slot (511), so building tables under it in the
     * live PML4 cannot disturb an existing mapping. */
    const uint64_t test_va = 0xFFFFFF0000000000ULL;
    CHECK(vmm_pml4_index(test_va) == 510, "test VA -> PML4 index 510");
    CHECK(vmm_pdpt_index(test_va) == 0,   "test VA -> PDPT index 0");
    CHECK(vmm_pd_index(test_va)   == 0,   "test VA -> PD index 0");
    CHECK(vmm_pt_index(test_va)   == 0,   "test VA -> PT index 0");
    CHECK(vmm_page_offset(test_va) == 0,  "test VA -> offset 0");

    /* --- 1b. all-ones VA: every 9-bit index is 511, offset 0xFFF ------ */
    const uint64_t ones = 0xFFFFFFFFFFFFFFFFULL;
    CHECK(vmm_pml4_index(ones) == 511, "all-ones VA -> PML4 index 511");
    CHECK(vmm_pdpt_index(ones) == 511, "all-ones VA -> PDPT index 511");
    CHECK(vmm_pd_index(ones)   == 511, "all-ones VA -> PD index 511");
    CHECK(vmm_pt_index(ones)   == 511, "all-ones VA -> PT index 511");
    CHECK(vmm_page_offset(ones) == 0xFFF, "all-ones VA -> offset 0xFFF");

    /* --- 1c. four distinct indices (asymmetric input) ----------------- */
    /* Build a VA with PML4=1, PDPT=2, PD=3, PT=4, offset=0x5. Canonicity is
     * irrelevant to pure index math, so a low address is fine here. */
    const uint64_t mixed = (1ULL << 39) | (2ULL << 30) | (3ULL << 21)
                         | (4ULL << 12) | 0x5ULL;
    CHECK(vmm_pml4_index(mixed) == 1, "mixed VA -> PML4 index 1");
    CHECK(vmm_pdpt_index(mixed) == 2, "mixed VA -> PDPT index 2");
    CHECK(vmm_pd_index(mixed)   == 3, "mixed VA -> PD index 3");
    CHECK(vmm_pt_index(mixed)   == 4, "mixed VA -> PT index 4");
    CHECK(vmm_page_offset(mixed) == 0x5, "mixed VA -> offset 0x5");

    /* --- 2. entry encode / decode round-trip -------------------------- */
    /* Page-aligned phys below 4 GiB, present+writable. */
    uint64_t e1 = vmm_make_entry(0x1234000ULL, VMM_PRESENT | VMM_WRITE);
    CHECK(e1 == 0x1234003ULL, "make_entry(0x1234000, P|W) == 0x1234003");
    CHECK(vmm_entry_phys(e1) == 0x1234000ULL, "entry_phys recovers 0x1234000");
    CHECK((e1 & 0xFFFULL) == 0x3ULL, "entry flags are exactly P|W");

    /* Flags occupy only the low 12 bits; a full P|W|U set survives. */
    uint64_t e2 = vmm_make_entry(0x1000ULL, VMM_PRESENT | VMM_WRITE | VMM_USER);
    CHECK((e2 & 0xFFFULL) == 0x7ULL, "make_entry preserves P|W|U in low 12 bits");
    CHECK(vmm_entry_phys(e2) == 0x1000ULL, "entry_phys recovers 0x1000 with U set");

    /* A sub-page-aligned phys must be masked down to its page boundary, so a
     * stray low bit can never masquerade as a flag (or vice versa). */
    uint64_t e3 = vmm_make_entry(0x1234FFFULL, VMM_PRESENT);
    CHECK(vmm_entry_phys(e3) == 0x1234000ULL, "make_entry masks phys to page boundary");
    CHECK((e3 & 0xFFFULL) == 0x1ULL, "masked phys does not leak into flag bits");

    /* Physical address ABOVE 4 GiB: the [51:12] field is full-width, so the
     * high bits must survive even though the PMM only tracks < 4 GiB. */
    uint64_t hi_phys = 0x123456000ULL; /* ~4.55 GiB, page-aligned */
    uint64_t e4 = vmm_make_entry(hi_phys, VMM_PRESENT | VMM_WRITE);
    CHECK(vmm_entry_phys(e4) == hi_phys, "entry_phys round-trips a >4 GiB frame base");
    CHECK((e4 & 0xFFFULL) == 0x3ULL, ">4 GiB entry still carries correct flags");

    /* Highest representable frame base in the 52-bit phys space. */
    uint64_t max_phys = 0x000FFFFFFFFFF000ULL;
    uint64_t e5 = vmm_make_entry(max_phys, VMM_PRESENT);
    CHECK(vmm_entry_phys(e5) == max_phys, "entry_phys round-trips the max [51:12] frame");

    /* --- 3. flag bit constants --------------------------------------- */
    CHECK(VMM_PRESENT == 0x1ULL,  "VMM_PRESENT == bit 0");
    CHECK(VMM_WRITE   == 0x2ULL,  "VMM_WRITE   == bit 1");
    CHECK(VMM_USER    == 0x4ULL,  "VMM_USER    == bit 2");
    CHECK(VMM_HUGE    == 0x80ULL, "VMM_HUGE    == bit 7 (PS)");
    CHECK(VMM_ADDR_MASK == 0x000FFFFFFFFFF000ULL, "VMM_ADDR_MASK == bits [51:12]");
    CHECK(VMM_NOT_MAPPED == 0xFFFFFFFFFFFFFFFFULL, "VMM_NOT_MAPPED == ~0");
    CHECK(VMM_PAGE_SIZE == 4096ULL, "VMM_PAGE_SIZE == 4096");

    printf("test_vmm: %d checks, %d failure(s)\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
