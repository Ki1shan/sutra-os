/*
 * tests/kernel/test_thread_pmm.c
 *
 * v0.3 Stage B: thread_create()/thread_destroy() against a REAL PMM
 * (kernel/mm/pmm.c), not a caller-supplied fake stack — possible on the
 * host precisely because pmm.c has zero hardware dependency (ADR-0008),
 * the same property that made tests/kernel/test_pmm.c possible in v0.2.
 * Uses the identical fabricated-memmap pattern as test_pmm.c.
 *
 * Covers exactly what Stage B's plan asked for: allocation, alignment,
 * ownership, release, exhaustion, double-free protection, and
 * interaction with existing (v0.2) PMM behavior.
 *
 * Build/run:
 *   gcc -Wall -Wextra -Ikernel/include -o /tmp/test_thread_pmm \
 *       tests/kernel/test_thread_pmm.c \
 *       kernel/mm/pmm.c kernel/proc/process.c kernel/proc/thread.c
 *   /tmp/test_thread_pmm
 */

#include <stdio.h>
#include <stdint.h>
#include "../../kernel/include/limine.h"
#include "../../kernel/mm/pmm.h"
#include "../../kernel/proc/process.h"
#include "../../kernel/proc/thread.h"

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

/* Identical pattern to test_pmm.c's build_memmap(). */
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

static void test_thread_create_allocates_real_page(void)
{
    printf("\n-- thread_create: allocates a real page-aligned stack via PMM --\n");

    struct limine_memmap_entry entries[] = {
        { .base = 0x1000, .length = 0x3000, .type = LIMINE_MEMMAP_USABLE }, /* 3 pages */
    };
    pmm_init(build_memmap(entries, 1));

    struct process p;
    process_init(&p, "owner");

    struct thread t;
    int ok = thread_create(&t, &p);

    CHECK(ok == 1, "thread_create succeeds when PMM has usable pages available");
    CHECK(t.stack_base != NULL, "thread's stack_base is a real, non-NULL allocated address");
    CHECK((uint64_t)(uintptr_t)t.stack_base % PMM_PAGE_SIZE == 0, "allocated stack_base is page-aligned");
    CHECK(t.stack_size == PMM_PAGE_SIZE, "stack_size is exactly one page, per the v0.3 Stage B design decision");
    CHECK(t.context.rsp % 16 == 0, "initial rsp computed from the real allocated stack is still 16-byte aligned");
}

static void test_thread_create_distinct_stacks(void)
{
    printf("\n-- thread_create: multiple threads get distinct, non-overlapping stacks --\n");

    struct limine_memmap_entry entries[] = {
        { .base = 0x1000, .length = 0x4000, .type = LIMINE_MEMMAP_USABLE }, /* 4 pages */
    };
    pmm_init(build_memmap(entries, 1));

    struct process p;
    process_init(&p, "owner");

    struct thread t1, t2, t3;
    CHECK(thread_create(&t1, &p) == 1, "first thread creation succeeds");
    CHECK(thread_create(&t2, &p) == 1, "second thread creation succeeds");
    CHECK(thread_create(&t3, &p) == 1, "third thread creation succeeds");

    CHECK(t1.stack_base != t2.stack_base && t2.stack_base != t3.stack_base && t1.stack_base != t3.stack_base,
          "three threads created in sequence get three distinct stack addresses");
}

static void test_thread_create_exhaustion(void)
{
    printf("\n-- thread_create: PMM exhaustion is reported, not corrupted through --\n");

    struct limine_memmap_entry entries[] = {
        { .base = 0x1000, .length = 0x2000, .type = LIMINE_MEMMAP_USABLE }, /* exactly 2 pages */
    };
    pmm_init(build_memmap(entries, 1));

    struct process p;
    process_init(&p, "owner");

    struct thread t1, t2, t3;
    CHECK(thread_create(&t1, &p) == 1, "first of two available pages allocates successfully");
    CHECK(thread_create(&t2, &p) == 1, "second of two available pages allocates successfully");
    CHECK(thread_create(&t3, &p) == 0, "third creation correctly fails: PMM has no more usable pages");
    CHECK(p.thread_count == 2, "the failed third thread was never registered with its would-be owner");
}

static void test_thread_destroy_frees_and_is_reusable(void)
{
    printf("\n-- thread_destroy: frees the stack, page becomes reusable --\n");

    struct limine_memmap_entry entries[] = {
        { .base = 0x1000, .length = 0x1000, .type = LIMINE_MEMMAP_USABLE }, /* exactly 1 page */
    };
    pmm_init(build_memmap(entries, 1));

    struct process p;
    process_init(&p, "owner");

    struct thread t1;
    CHECK(thread_create(&t1, &p) == 1, "the one available page allocates successfully");

    struct thread t2;
    CHECK(thread_create(&t2, &p) == 0, "a second thread correctly fails: the only page is already owned by t1");

    void *freed_addr = t1.stack_base;
    thread_destroy(&t1);

    CHECK(t1.state == THREAD_TERMINATED, "destroyed thread's state is THREAD_TERMINATED");
    CHECK(t1.stack_base == NULL, "destroyed thread's stack_base is cleared, not left dangling");
    CHECK(p.thread_count == 0, "owner's thread_count reflects the destroyed thread's removal");

    struct thread t3;
    CHECK(thread_create(&t3, &p) == 1, "after destroy(), the freed page is allocatable again");
    CHECK(t3.stack_base == freed_addr, "the reused page is the exact same address t1 previously held (lowest-free-first policy)");
}

static void test_thread_destroy_double_call_is_safe(void)
{
    printf("\n-- thread_destroy: calling it twice does not double-free or corrupt PMM state --\n");

    struct limine_memmap_entry entries[] = {
        { .base = 0x1000, .length = 0x2000, .type = LIMINE_MEMMAP_USABLE }, /* 2 pages */
    };
    pmm_init(build_memmap(entries, 1));

    struct process p;
    process_init(&p, "owner");

    struct thread t1;
    thread_create(&t1, &p);

    uint64_t free_before = pmm_free_pages();
    thread_destroy(&t1);
    uint64_t free_after_first = pmm_free_pages();
    CHECK(free_after_first == free_before + 1, "first destroy() correctly returns exactly one page to the PMM");

    thread_destroy(&t1); /* second call on the same, already-destroyed thread */
    uint64_t free_after_second = pmm_free_pages();
    CHECK(free_after_second == free_after_first, "second destroy() call is a no-op — does not double-free or inflate free_pages");
    CHECK(t1.state == THREAD_TERMINATED, "state remains THREAD_TERMINATED after the redundant call");
}

static void test_thread_destroy_never_frees_reserved_memory(void)
{
    printf("\n-- thread_destroy: interaction with v0.2's invalid-free protection (ADR-0009) --\n");
    printf("   (defense in depth: even if a bug ever handed a thread a bogus/reserved\n");
    printf("    stack_base, the underlying PMM must still refuse to free it)\n");

    struct limine_memmap_entry entries[] = {
        { .base = 0x2000, .length = 0x1000, .type = LIMINE_MEMMAP_RESERVED },
        { .base = 0x1000, .length = 0x1000, .type = LIMINE_MEMMAP_USABLE },
    };
    pmm_init(build_memmap(entries, 2));

    struct process p;
    process_init(&p, "owner");

    struct thread t;
    /* Deliberately construct a thread whose stack_base points into the
     * RESERVED region — simulating a hypothetical future bug, not
     * something thread_create() itself would ever do (it only ever
     * uses physical_page_alloc()'s real return value). Using a
     * non-zero reserved address (0x2000) deliberately — 0x0 would
     * collide with thread_destroy()'s own NULL check and the test
     * would pass for the wrong reason (skipped, not rejected by PMM). */
    thread_init(&t, &p, (void *)0x2000, PMM_PAGE_SIZE);

    uint64_t free_before = pmm_free_pages();
    thread_destroy(&t);
    uint64_t free_after = pmm_free_pages();

    CHECK(free_after == free_before, "destroying a thread with a bogus RESERVED stack_base does not corrupt PMM free_pages (ADR-0009's protection holds through this layer too)");
}

static void dummy_entry_a(void) { }
static void dummy_entry_b(void) { }

/*
 * Real, host-writable memory — NOT PMM-backed (thread_create()). This
 * matters: thread_prepare_entry() actually WRITES through the stack
 * pointer, unlike every other Stage A/B function, which only ever
 * treats stack_base/rsp as opaque numeric values (compared, aligned,
 * never dereferenced) — exactly like test_pmm.c never dereferences the
 * addresses physical_page_alloc() returns. Those addresses are only
 * real, valid, dereferenceable memory inside the actual kernel (via
 * Limine's identity map, ADR-0006) — on this host test process, a
 * small PMM-style address like 0x1000 is unmapped, and writing through
 * it is a genuine segfault, not a bug in the code under test. This was
 * found the hard way (a real SIGSEGV) before being understood and
 * fixed here — see this file's own history/commit for the exact
 * diagnosis, kept as a reminder for any future test added to this file. */
static uint8_t prepare_entry_test_stack_a[4096];
static uint8_t prepare_entry_test_stack_b[4096];

static void test_thread_prepare_entry_writes_correct_address(void)
{
    printf("\n-- thread_prepare_entry: writes the entry address at the correct stack location --\n");

    struct process p;
    process_init(&p, "owner");

    struct thread t;
    thread_init(&t, &p, prepare_entry_test_stack_a, sizeof(prepare_entry_test_stack_a));

    uint64_t rsp_before = t.context.rsp;
    CHECK(rsp_before % 16 == 0, "before thread_prepare_entry, rsp is 16-byte aligned (thread_init's raw stack top)");

    thread_prepare_entry(&t, dummy_entry_a);

    CHECK(t.context.rsp == rsp_before - 8, "thread_prepare_entry moves rsp down by exactly 8 bytes (room for one return address)");
    CHECK(t.context.rsp % 16 == 8, "after thread_prepare_entry, rsp is 8-mod-16 — correct per the ABI's function-entry convention, not a bug");

    uint64_t *written = (uint64_t *)(uintptr_t)t.context.rsp;
    CHECK(*written == (uint64_t)(uintptr_t)dummy_entry_a, "the entry function's real address was actually written to the stack at the new rsp location");
}

static void test_thread_prepare_entry_distinct_per_thread(void)
{
    printf("\n-- thread_prepare_entry: distinct entry points for distinct threads --\n");

    struct process p;
    process_init(&p, "owner");

    struct thread t1, t2;
    thread_init(&t1, &p, prepare_entry_test_stack_a, sizeof(prepare_entry_test_stack_a));
    thread_init(&t2, &p, prepare_entry_test_stack_b, sizeof(prepare_entry_test_stack_b));

    thread_prepare_entry(&t1, dummy_entry_a);
    thread_prepare_entry(&t2, dummy_entry_b);

    uint64_t *written1 = (uint64_t *)(uintptr_t)t1.context.rsp;
    uint64_t *written2 = (uint64_t *)(uintptr_t)t2.context.rsp;

    CHECK(*written1 == (uint64_t)(uintptr_t)dummy_entry_a, "t1's stack correctly holds dummy_entry_a's address");
    CHECK(*written2 == (uint64_t)(uintptr_t)dummy_entry_b, "t2's stack correctly holds dummy_entry_b's address, not t1's");
    CHECK(*written1 != *written2, "the two threads' prepared entry points are genuinely distinct");
}

int main(void)
{
    test_thread_create_allocates_real_page();
    test_thread_create_distinct_stacks();
    test_thread_create_exhaustion();
    test_thread_destroy_frees_and_is_reusable();
    test_thread_destroy_double_call_is_safe();
    test_thread_destroy_never_frees_reserved_memory();
    test_thread_prepare_entry_writes_correct_address();
    test_thread_prepare_entry_distinct_per_thread();

    printf("\n=== %d/%d tests passed ===\n", tests_run - tests_failed, tests_run);
    return tests_failed == 0 ? 0 : 1;
}
