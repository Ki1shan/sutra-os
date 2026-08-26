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
 *   4. (v0.4 F-D) user_range_pages(): the ring-3 buffer page-span arithmetic
 *      that guards every syscall pointer — the off-by-one (a range ending
 *      exactly on a page boundary must not spill into the next page) and the
 *      64-bit overflow trap (a wrapped range must be rejected outright). This
 *      is the pure half of vmm_range_user_accessible(); the table walk it feeds
 *      is QEMU-only, but this arithmetic is exactly the part worth pinning down
 *      here, which is why F-D adds a REAL host test rather than a vacuous one.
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

    /* --- 4. user_range_pages: ring-3 buffer page-span math (F-D) --------- */
    /* The pure arithmetic half of the syscall pointer check — the part with the
     * off-by-one and overflow traps — split out of vmm.c's table walk precisely
     * so it can be pinned down here (the walk itself is QEMU-only). */
    uint64_t fp, lp;

    /* len == 0: empty buffer touches no page; returns 0 and writes NEITHER out
     * param, so the caller then dereferences nothing. */
    fp = 0xdeadULL; lp = 0xbeefULL;
    CHECK(user_range_pages(0x1000ULL, 0, &fp, &lp) == 0, "len==0 -> 0 (empty range)");
    CHECK(fp == 0xdeadULL && lp == 0xbeefULL, "len==0 leaves out-params untouched");

    /* Single byte mid-page -> that one page, first == last. */
    fp = lp = 0;
    CHECK(user_range_pages(0x1234ULL, 1, &fp, &lp) == 1, "1 byte -> 1 (valid)");
    CHECK(fp == 0x1000ULL && lp == 0x1000ULL, "1 byte at 0x1234 -> page 0x1000 only");

    /* Aligned start, length EXACTLY one page: must NOT spill into the next page
     * (last is computed from va+len-1, not va+len). This is the off-by-one. */
    fp = lp = 0;
    CHECK(user_range_pages(0x1000ULL, 0x1000ULL, &fp, &lp) == 1, "exact page -> 1");
    CHECK(fp == 0x1000ULL && lp == 0x1000ULL, "aligned 4096-byte range stays in ONE page");

    /* One byte past that boundary: now spans two pages. */
    fp = lp = 0;
    CHECK(user_range_pages(0x1000ULL, 0x1001ULL, &fp, &lp) == 1, "page+1 -> 1");
    CHECK(fp == 0x1000ULL && lp == 0x2000ULL, "4097-byte range spans exactly two pages");

    /* Unaligned start straddling a boundary with a tiny length. */
    fp = lp = 0;
    CHECK(user_range_pages(0x1FFFULL, 2, &fp, &lp) == 1, "straddling 2 bytes -> 1");
    CHECK(fp == 0x1000ULL && lp == 0x2000ULL, "2 bytes across 0x2000 -> pages 0x1000..0x2000");

    /* Page zero is a normal, representable range (whether it is *mapped* is the
     * VMM walk's concern, not this arithmetic's). */
    fp = lp = 0xdeadULL;
    CHECK(user_range_pages(0, 1, &fp, &lp) == 1, "va=0 len=1 -> 1");
    CHECK(fp == 0 && lp == 0, "va=0 -> page 0");

    /* Overflow: va + len wraps past 2^64. Must return -1 and leave out-params
     * untouched, so a wrapped range can never be walked. */
    fp = 0xdeadULL; lp = 0xbeefULL;
    CHECK(user_range_pages(0xFFFFFFFFFFFFFFFFULL, 2, &fp, &lp) == -1, "va=~0 len=2 -> -1 (wrap)");
    CHECK(fp == 0xdeadULL && lp == 0xbeefULL, "overflow leaves out-params untouched");

    /* A range ending EXACTLY at 2^64 (last byte 0xFFFF...FFFF) wraps va+len to
     * 0; treated as overflow. A conservative, safe false-negative — no ring-3
     * buffer lives at the very top of the 64-bit address space. */
    fp = 0xdeadULL; lp = 0xbeefULL;
    CHECK(user_range_pages(0xFFFFFFFFFFFFF000ULL, 0x1000ULL, &fp, &lp) == -1,
          "range ending at 2^64 -> -1 (conservative)");

    /* Just below that: an aligned top page whose end does NOT wrap. */
    fp = lp = 0;
    CHECK(user_range_pages(0xFFFFFFFFFFFFE000ULL, 0x1000ULL, &fp, &lp) == 1,
          "top non-wrapping page range -> 1");
    CHECK(fp == 0xFFFFFFFFFFFFE000ULL && lp == 0xFFFFFFFFFFFFE000ULL,
          "aligned page just below the top stays in one page");

    /* --- 5. NX bit encoding (F-F) ------------------------------------- */
    /* NX lives at bit 63, ABOVE the low-12 flag field, so vmm_make_entry masks
     * and carries it SEPARATELY. The pre-F-F form (flags & 0xFFF) would have
     * silently dropped it — these checks pin that it survives, and that nothing
     * between bit 12 and bit 62 leaks through. */
    CHECK(VMM_NX == (1ULL << 63), "VMM_NX == bit 63");

    uint64_t nx1 = vmm_make_entry(0x2000ULL, VMM_PRESENT | VMM_USER | VMM_NX);
    CHECK((nx1 & VMM_NX) != 0, "make_entry carries NX (bit 63)");
    CHECK(vmm_entry_phys(nx1) == 0x2000ULL, "entry_phys recovers frame with NX set");
    CHECK((nx1 & 0xFFFULL) == 0x5ULL, "NX entry keeps P|U in low 12 bits");

    uint64_t nonx = vmm_make_entry(0x2000ULL, VMM_PRESENT | VMM_USER);
    CHECK((nonx & VMM_NX) == 0, "make_entry leaves NX clear when not requested");

    /* A stray bit between the low-12 field and bit 63 must be dropped, while NX
     * is still carried: only bits [51:12], [11:0], and 63 may appear. */
    uint64_t stray = vmm_make_entry(0x2000ULL, VMM_PRESENT | (1ULL << 20) | VMM_NX);
    CHECK((stray & (1ULL << 20)) == 0, "make_entry drops a stray mid bit (bit 20)");
    CHECK((stray & VMM_NX) != 0, "make_entry still carries NX alongside a dropped stray bit");
    CHECK((stray & 0xFFFULL) == 0x1ULL, "stray-bit entry keeps only P in low 12 bits");

    /* --- 6. vmm_leaf_ok: the ring-3 pointer permission predicate (F-F) --- */
    /* The pure half of vmm_range_user_accessible() (read: PRESENT|USER) and
     * vmm_range_user_writable() (write: PRESENT|USER|WRITE). NX must be
     * IRRELEVANT to both — it gates instruction fetch only, never data access. */
    const uint64_t READ_REQ  = VMM_PRESENT | VMM_USER;
    const uint64_t WRITE_REQ = VMM_PRESENT | VMM_USER | VMM_WRITE;

    /* An absent (zero) entry satisfies no non-zero requirement. */
    CHECK(vmm_leaf_ok(0, READ_REQ) == 0, "leaf_ok: absent entry fails read mask");
    CHECK(vmm_leaf_ok(0, WRITE_REQ) == 0, "leaf_ok: absent entry fails write mask");

    /* Present + user (read-only) leaf: passes the read mask, FAILS the write mask. */
    uint64_t ro_user = vmm_make_entry(0x3000ULL, VMM_PRESENT | VMM_USER);
    CHECK(vmm_leaf_ok(ro_user, READ_REQ) == 1, "leaf_ok: P|U leaf passes read mask");
    CHECK(vmm_leaf_ok(ro_user, WRITE_REQ) == 0, "leaf_ok: P|U (RO) leaf fails write mask");

    /* Present but SUPERVISOR (USER clear): fails the read mask — this is what
     * keeps a ring-3 pointer from naming kernel memory. */
    uint64_t supervisor = vmm_make_entry(0x3000ULL, VMM_PRESENT | VMM_WRITE);
    CHECK(vmm_leaf_ok(supervisor, READ_REQ) == 0, "leaf_ok: present-supervisor leaf fails read mask");

    /* Present + user + write: passes both masks. */
    uint64_t rw_user = vmm_make_entry(0x3000ULL, VMM_PRESENT | VMM_USER | VMM_WRITE);
    CHECK(vmm_leaf_ok(rw_user, READ_REQ) == 1, "leaf_ok: P|U|W leaf passes read mask");
    CHECK(vmm_leaf_ok(rw_user, WRITE_REQ) == 1, "leaf_ok: P|U|W leaf passes write mask");

    /* NX is irrelevant to data access: an NX user page is still readable, and an
     * NX writable user page is still writable, by these predicates. */
    uint64_t ro_user_nx = vmm_make_entry(0x3000ULL, VMM_PRESENT | VMM_USER | VMM_NX);
    CHECK(vmm_leaf_ok(ro_user_nx, READ_REQ) == 1, "leaf_ok: NX does not block the read mask");
    uint64_t rw_user_nx = vmm_make_entry(0x3000ULL, VMM_PRESENT | VMM_USER | VMM_WRITE | VMM_NX);
    CHECK(vmm_leaf_ok(rw_user_nx, WRITE_REQ) == 1, "leaf_ok: NX does not block the write mask");

    printf("test_vmm: %d checks, %d failure(s)\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
