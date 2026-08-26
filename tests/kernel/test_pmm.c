/*
 * tests/kernel/test_pmm.c
 *
 * Real, runnable unit tests for kernel/mm/pmm.c — compiled and executed
 * natively on the host (not inside the kernel), since pmm.c deliberately
 * has zero hardware dependencies. This is the one piece of v0.2 this
 * implementation environment can actually prove rather than assert; the
 * full kernel boot still needs the real toolchain/QEMU/VirtualBox on
 * your machine, same constraint as v0.1.
 *
 * Covers every category from the v0.2 spec's §12 "Frame allocator" and
 * "Memory-map parsing" test requirements:
 *   - multiple regions, usable, reserved, unusual/small regions
 *   - allocation succeeds when frames are available
 *   - allocated frames do not overlap
 *   - released frames can be reused
 *   - allocator never returns reserved memory
 *   - exhaustion is handled correctly
 *
 * No test framework dependency — plain C, printf, exit codes. Build/run:
 *   gcc -Wall -Wextra -Ikernel/include -o /tmp/test_pmm \
 *       tests/kernel/test_pmm.c kernel/mm/pmm.c
 *   /tmp/test_pmm
 */

#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "../../kernel/include/limine.h"
#include "../../kernel/mm/pmm.h"

static int tests_run = 0;
static int tests_failed = 0;

#define CHECK(cond, msg) do { \
    tests_run++; \
    if (!(cond)) { \
        tests_failed++; \
        printf("FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); \
    } else { \
        printf("PASS: %s\n", msg); \
    } \
} while (0)

/* Builds a fake Limine memmap response for testing, entirely in host
 * memory — pmm.c never dereferences anything beyond what this file
 * provides, so no real bootloader is needed to exercise its logic. */
static struct limine_memmap_response *build_memmap(struct limine_memmap_entry *entries, uint64_t count)
{
    static struct limine_memmap_entry *entry_ptrs[16];
    static struct limine_memmap_response resp;

    for (uint64_t i = 0; i < count; i++) {
        entry_ptrs[i] = &entries[i];
    }
    resp.revision = 0;
    resp.entry_count = count;
    resp.entries = entry_ptrs;
    return &resp;
}

static void test_memmap_parsing(void)
{
    printf("\n-- memory-map parsing --\n");

    /* Multiple regions: usable, reserved, ACPI, a small (single-page)
     * usable region, and a bootloader-reclaimable region (should be
     * ignored — not USABLE). */
    struct limine_memmap_entry entries[] = {
        { .base = 0x0000,     .length = 0x1000,     .type = LIMINE_MEMMAP_RESERVED },
        { .base = 0x1000,     .length = 0x9000,     .type = LIMINE_MEMMAP_USABLE }, /* 9 pages */
        { .base = 0xA000,     .length = 0x1000,     .type = LIMINE_MEMMAP_ACPI_RECLAIMABLE },
        { .base = 0xB000,     .length = 0x1000,     .type = LIMINE_MEMMAP_USABLE }, /* 1 page, "unusual/small" */
        { .base = 0xC000,     .length = 0x2000,     .type = LIMINE_MEMMAP_BOOTLOADER_RECLAIMABLE },
        { .base = 0x100000,   .length = 0x100000,   .type = LIMINE_MEMMAP_KERNEL_AND_MODULES },
    };
    struct limine_memmap_response *memmap = build_memmap(entries, 6);

    pmm_init(memmap);

    /* 9 pages + 1 page = 10 usable pages total; everything else
     * (reserved, ACPI, bootloader-reclaimable, kernel/modules) must
     * NOT be counted, even though bootloader-reclaimable and
     * kernel/modules will eventually become usable in later
     * milestones — v0.2 doesn't reclaim them yet. */
    CHECK(pmm_total_usable_pages() == 10, "exactly the USABLE-typed pages are counted, nothing else");
    CHECK(pmm_free_pages() == 10, "all usable pages start free");
}

static void test_alloc_basic(void)
{
    printf("\n-- frame allocator: basic alloc/free --\n");

    struct limine_memmap_entry entries[] = {
        { .base = 0x1000, .length = 0x5000, .type = LIMINE_MEMMAP_USABLE }, /* 5 pages, starting above frame 0 like real Limine memmaps do */
    };
    pmm_init(build_memmap(entries, 1));

    void *p1 = physical_page_alloc();
    CHECK(p1 != NULL, "first allocation succeeds when frames are available");
    CHECK(pmm_free_pages() == 4, "free count decrements on allocation");

    void *p2 = physical_page_alloc();
    CHECK(p2 != NULL, "second allocation succeeds");
    CHECK(p1 != p2, "allocated frames do not overlap (distinct addresses)");
    CHECK((uintptr_t)p1 % PMM_PAGE_SIZE == 0, "allocated address is page-aligned");
    CHECK((uintptr_t)p2 % PMM_PAGE_SIZE == 0, "allocated address is page-aligned");

    physical_page_free(p1);
    CHECK(pmm_free_pages() == 4, "free count increments on release");

    void *p3 = physical_page_alloc();
    CHECK(p3 == p1, "released frame is reused by the next allocation (lowest-free-first policy)");

    /* Double-free: must not corrupt state. */
    physical_page_free(p3);
    uint64_t after_first_free = pmm_free_pages();
    physical_page_free(p3);
    CHECK(pmm_free_pages() == after_first_free, "double-free is a no-op, not corruption");
}

static void test_never_allocates_reserved(void)
{
    printf("\n-- frame allocator: never returns reserved memory --\n");

    /* Usable region sandwiched between two reserved regions. Allocate
     * every usable frame and confirm none of them land in the
     * surrounding reserved ranges. */
    struct limine_memmap_entry entries[] = {
        { .base = 0x0000, .length = 0x3000, .type = LIMINE_MEMMAP_RESERVED },
        { .base = 0x3000, .length = 0x3000, .type = LIMINE_MEMMAP_USABLE }, /* 3 pages: 0x3000-0x5FFF */
        { .base = 0x6000, .length = 0x3000, .type = LIMINE_MEMMAP_RESERVED },
    };
    pmm_init(build_memmap(entries, 3));

    int all_in_range = 1;
    void *allocated[3];
    for (int i = 0; i < 3; i++) {
        allocated[i] = physical_page_alloc();
        uintptr_t addr = (uintptr_t)allocated[i];
        if (addr < 0x3000 || addr >= 0x6000) {
            all_in_range = 0;
        }
    }
    CHECK(all_in_range, "every allocated frame falls within the USABLE region, none in RESERVED");

    void *p4 = physical_page_alloc();
    CHECK(p4 == NULL, "allocator refuses to allocate past the usable region's exhaustion, not spilling into reserved memory");
}

static void test_exhaustion(void)
{
    printf("\n-- frame allocator: exhaustion handled correctly --\n");

    struct limine_memmap_entry entries[] = {
        { .base = 0x1000, .length = 0x2000, .type = LIMINE_MEMMAP_USABLE }, /* exactly 2 pages, above frame 0 */
    };
    pmm_init(build_memmap(entries, 1));

    void *p1 = physical_page_alloc();
    void *p2 = physical_page_alloc();
    CHECK(p1 != NULL && p2 != NULL, "both available frames allocate successfully");

    void *p3 = physical_page_alloc();
    CHECK(p3 == NULL, "exhaustion returns NULL deterministically, not a crash or garbage address");

    /* Confirm exhaustion isn't sticky/broken: freeing one frame makes
     * exactly one more allocation possible again. */
    physical_page_free(p1);
    void *p4 = physical_page_alloc();
    CHECK(p4 != NULL, "allocation succeeds again after freeing from an exhausted state");
    void *p5 = physical_page_alloc();
    CHECK(p5 == NULL, "exhausted again correctly after that one slot is consumed");
}

static void test_no_memmap(void)
{
    printf("\n-- frame allocator: no memmap provided --\n");

    pmm_init(NULL);
    CHECK(pmm_total_usable_pages() == 0, "NULL memmap results in zero usable pages, not undefined behavior");
    CHECK(physical_page_alloc() == NULL, "allocation correctly fails with no memmap rather than returning garbage");
}

static void test_frame_zero_never_allocated(void)
{
    printf("\n-- frame allocator: frame 0 / address 0x0 is never allocatable --\n");
    printf("   (regression test — this exact collision with the NULL sentinel\n");
    printf("    was caught by this test file, then fixed in pmm.c, not assumed safe)\n");

    /* Deliberately fabricate a memmap that claims address 0x0 is
     * USABLE — something real Limine guarantees it never does, but
     * pmm_init() must not rely solely on that guarantee, since NULL
     * doubles as both "address 0x0" and "allocation failed." */
    struct limine_memmap_entry entries[] = {
        { .base = 0x0000, .length = 0x3000, .type = LIMINE_MEMMAP_USABLE }, /* claims frame 0 usable */
    };
    pmm_init(build_memmap(entries, 1));

    /* 3 pages claimed, but frame 0 must be defensively excluded. */
    CHECK(pmm_total_usable_pages() == 2, "frame 0 is excluded from the usable count even when a memmap entry claims it");

    void *p1 = physical_page_alloc();
    void *p2 = physical_page_alloc();
    CHECK((uintptr_t)p1 != 0, "first allocation is never address 0x0");
    CHECK((uintptr_t)p2 != 0, "second allocation is never address 0x0 either");
    CHECK(p1 != NULL && p2 != NULL, "both real allocations return non-NULL, unambiguous pointers");

    void *p3 = physical_page_alloc();
    CHECK(p3 == NULL, "correctly exhausted after the 2 legitimately allocatable pages (not 3)");
}

static void test_invalid_free_reserved_frame(void)
{
    printf("\n-- frame allocator: free() rejects a RESERVED frame that was never allocated --\n");
    printf("   (regression test for a real bug found during v0.2 audit: freeing an\n");
    printf("    address inside a RESERVED region used to succeed and corrupt the\n");
    printf("    allocator into believing that reserved memory was free)\n");

    struct limine_memmap_entry entries[] = {
        { .base = 0x0000, .length = 0x3000, .type = LIMINE_MEMMAP_RESERVED },
        { .base = 0x3000, .length = 0x3000, .type = LIMINE_MEMMAP_USABLE },
    };
    pmm_init(build_memmap(entries, 2));

    uint64_t free_before = pmm_free_pages();
    physical_page_free((void *)0x1000); /* inside the RESERVED region, never allocated */
    uint64_t free_after = pmm_free_pages();
    CHECK(free_after == free_before, "freeing a RESERVED address does not change free_pages");

    void *p = physical_page_alloc();
    CHECK((uintptr_t)p != 0x1000, "allocator never hands out the RESERVED address after the rejected free");
    CHECK(p != NULL, "the legitimate USABLE region is still allocatable afterward");
}

static void test_invalid_free_frame_zero(void)
{
    printf("\n-- frame allocator: free() rejects address 0x0 even though init excluded it --\n");
    printf("   (regression test for a real bug found during v0.2 audit: freeing\n");
    printf("    address 0x0 used to defeat pmm_init's frame-0 protection and cause\n");
    printf("    a later allocation to return 0x0, indistinguishable from failure)\n");

    struct limine_memmap_entry entries[] = {
        { .base = 0x0000, .length = 0x3000, .type = LIMINE_MEMMAP_USABLE },
    };
    pmm_init(build_memmap(entries, 1));

    uint64_t free_before = pmm_free_pages();
    physical_page_free((void *)0);
    uint64_t free_after = pmm_free_pages();
    CHECK(free_after == free_before, "freeing address 0x0 does not change free_pages");

    void *p1 = physical_page_alloc();
    void *p2 = physical_page_alloc();
    CHECK((uintptr_t)p1 != 0 && (uintptr_t)p2 != 0, "neither allocation after the rejected free(0) returns address 0x0");
    void *p3 = physical_page_alloc();
    CHECK(p3 == NULL, "correctly exhausted at 2 pages, not corrupted into having 3");
}

static void test_invalid_free_never_allocated_usable_frame(void)
{
    printf("\n-- frame allocator: free() on a USABLE frame that was never allocated --\n");
    printf("   (distinct from double-free: this frame started free and was never\n");
    printf("    handed out by alloc() at all — must be a no-op, not corruption)\n");

    struct limine_memmap_entry entries[] = {
        { .base = 0x1000, .length = 0x3000, .type = LIMINE_MEMMAP_USABLE }, /* 3 pages, none allocated yet */
    };
    pmm_init(build_memmap(entries, 1));

    uint64_t free_before = pmm_free_pages();
    physical_page_free((void *)0x2000); /* usable, currently free, never allocated */
    uint64_t free_after = pmm_free_pages();
    CHECK(free_after == free_before, "freeing a never-allocated but USABLE frame does not change free_pages");
}

static void test_contiguous_alloc(void)
{
    printf("\n-- frame allocator: contiguous multi-page alloc (v0.5 G-F, NIC DMA) --\n");

    /* 6 usable pages above frame 0: 0x1000..0x6FFF. */
    struct limine_memmap_entry entries[] = {
        { .base = 0x1000, .length = 0x6000, .type = LIMINE_MEMMAP_USABLE },
    };
    pmm_init(build_memmap(entries, 1));

    /* count==0 is a defined no-op returning NULL, allocating nothing. */
    CHECK(physical_pages_alloc_contiguous(0) == NULL, "count==0 returns NULL");
    CHECK(pmm_free_pages() == 6, "count==0 allocates nothing");

    /* A run of 3 must be physically contiguous and consume exactly 3 frames. */
    void *blk = physical_pages_alloc_contiguous(3);
    CHECK(blk != NULL, "a run of 3 contiguous frames is found when 6 are free");
    CHECK((uintptr_t)blk == 0x1000, "the run starts at the lowest free frame (0x1000)");
    CHECK((uintptr_t)blk % PMM_PAGE_SIZE == 0, "the contiguous block base is page-aligned");
    CHECK(pmm_free_pages() == 3, "exactly 3 frames were consumed");

    /* The 3 frames must actually be marked allocated: single-page allocs now
     * return the frames ABOVE the block, proving the block was reserved. */
    void *a = physical_page_alloc();
    void *b = physical_page_alloc();
    void *c = physical_page_alloc();
    CHECK((uintptr_t)a == 0x4000 && (uintptr_t)b == 0x5000 && (uintptr_t)c == 0x6000,
          "the three frames of the block are reserved (next single allocs start above it)");
    CHECK(pmm_free_pages() == 0, "the region is now exhausted");

    /* Freeing the block returns exactly 3 frames, contiguously reusable. */
    physical_pages_free_contiguous(blk, 3);
    CHECK(pmm_free_pages() == 3, "freeing the block returns exactly 3 frames");
    void *again = physical_pages_alloc_contiguous(3);
    CHECK(again == blk, "the freed contiguous block is reusable as a whole");
}

static void test_contiguous_alloc_fragmentation(void)
{
    printf("\n-- frame allocator: contiguous alloc respects fragmentation --\n");

    /* Two 2-page usable islands separated by a reserved gap: 0x1000..0x2FFF
     * and 0x5000..0x6FFF are usable; 0x3000..0x4FFF is reserved. The largest
     * contiguous free run is therefore 2, never 3 or 4. */
    struct limine_memmap_entry entries[] = {
        { .base = 0x1000, .length = 0x2000, .type = LIMINE_MEMMAP_USABLE },
        { .base = 0x3000, .length = 0x2000, .type = LIMINE_MEMMAP_RESERVED },
        { .base = 0x5000, .length = 0x2000, .type = LIMINE_MEMMAP_USABLE },
    };
    pmm_init(build_memmap(entries, 3));
    CHECK(pmm_free_pages() == 4, "4 usable pages across two islands");

    CHECK(physical_pages_alloc_contiguous(3) == NULL,
          "no run of 3 exists across the reserved gap (fragmentation respected)");
    CHECK(pmm_free_pages() == 4, "a failed contiguous alloc consumes nothing");

    void *first = physical_pages_alloc_contiguous(2);
    CHECK((uintptr_t)first == 0x1000, "the first 2-page island is allocated contiguously");
    void *second = physical_pages_alloc_contiguous(2);
    CHECK((uintptr_t)second == 0x5000, "the second 2-page island is the next contiguous run");
    CHECK(physical_pages_alloc_contiguous(1) == NULL, "both islands consumed — no frame left");
}

int main(void)
{
    test_memmap_parsing();
    test_alloc_basic();
    test_never_allocates_reserved();
    test_exhaustion();
    test_no_memmap();
    test_frame_zero_never_allocated();
    test_invalid_free_reserved_frame();
    test_invalid_free_frame_zero();
    test_invalid_free_never_allocated_usable_frame();
    test_contiguous_alloc();
    test_contiguous_alloc_fragmentation();

    printf("\n=== %d/%d tests passed ===\n", tests_run - tests_failed, tests_run);
    return tests_failed == 0 ? 0 : 1;
}
