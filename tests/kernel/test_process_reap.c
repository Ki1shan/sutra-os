/*
 * tests/kernel/test_process_reap.c
 *
 * v0.8 Phase 2 (process lifecycle / reaping). Host-side, deterministic proof of
 * the two properties process_teardown() (kernel/proc/spawn.c) depends on to
 * reclaim a process's per-thread resources without leaking:
 *
 *   1. ZOMBIE RETENTION. thread_exit() must NOT unlink the thread from its
 *      owner's thread list — process_remove_thread() is deliberately a no-op
 *      (kernel/proc/process.c) precisely so a later teardown walk over
 *      p->threads still finds every (now TERMINATED) thread to free it. If that
 *      no-op were ever "fixed" into a real unlink, reaping would walk an empty
 *      list and silently leak every thread's kernel stack + struct page. This
 *      test fails loudly if that regression is introduced.
 *
 *   2. TEARDOWN ARITHMETIC. Walking the zombie list and, per thread, freeing its
 *      kernel stack (thread_destroy) AND the page backing the thread struct
 *      itself returns EXACTLY the pages that were allocated — the free-page count
 *      comes back to the pre-allocation baseline, for one thread and for many.
 *
 * These use the REAL thread_create / thread_exit / thread_destroy / process_*
 * functions against the REAL PMM (kernel/mm/pmm.c) — all host-linkable by design
 * (ADR-0008), same pattern as test_thread_pmm.c. The one thing this test does
 * NOT cover is the address-space half of process_teardown()
 * (vmm_destroy_address_space): that needs real paging hardware, so it is proven
 * end-to-end instead — with exact per-cycle page accounting across repeated
 * spawn/exit/wait/reap cycles — by tests/integration/v0.8_lifecycle_test.py.
 *
 * NOTE on the thread struct's backing page: in the real kernel spawn.c allocates
 * the thread struct itself from the PMM (t = pmm_phys_to_virt(alloc())) and the
 * reaper frees that page. On this host process a raw PMM address is unmapped and
 * cannot be dereferenced, so the struct lives on the test's stack and a SEPARATE
 * PMM page stands in for "the struct's backing page" — the freeing arithmetic
 * (two pages reclaimed per thread) is identical, which is exactly what's under
 * test here. The real struct-page free is exercised for real by the QEMU test.
 *
 * Build/run (added to the Makefile `test` target):
 *   gcc -Wall -Wextra -DHOST_TEST -Ikernel/include -o build/test_process_reap \
 *       tests/kernel/test_process_reap.c \
 *       kernel/mm/pmm.c kernel/proc/process.c kernel/proc/thread.c \
 *       tests/kernel/mock_spinlock.c
 *   build/test_process_reap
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

/* Identical fabricated-memmap pattern to test_pmm.c / test_thread_pmm.c. */
static struct limine_memmap_response *build_memmap(struct limine_memmap_entry *entries, uint64_t count)
{
    static struct limine_memmap_entry *entry_ptrs[16];
    static struct limine_memmap_response resp;
    for (uint64_t i = 0; i < count; i++) entry_ptrs[i] = &entries[i];
    resp.revision = 0;
    resp.entry_count = count;
    resp.entries = entry_ptrs;
    return &resp;
}

/* Count the threads currently reachable by walking a process's owned-thread
 * list (via proc_next) — the exact traversal process_teardown() performs. */
static int proc_list_len(const struct process *p)
{
    int n = 0;
    for (const struct thread *t = p->threads; t != NULL; t = t->proc_next) n++;
    return n;
}

static int proc_list_contains(const struct process *p, const struct thread *needle)
{
    for (const struct thread *t = p->threads; t != NULL; t = t->proc_next)
        if (t == needle) return 1;
    return 0;
}

/*
 * The invariant the reaper is built on: a terminated thread stays on the list.
 */
static void test_thread_exit_retains_thread_as_zombie(void)
{
    printf("\n-- thread_exit: leaves the thread linked in owner->threads (zombie retention) --\n");

    struct limine_memmap_entry entries[] = {
        { .base = 0x1000, .length = 0x8000, .type = LIMINE_MEMMAP_USABLE }, /* 8 pages */
    };
    pmm_init(build_memmap(entries, 1));

    struct process p;
    process_init(&p, "owner");

    struct thread t1, t2, t3;
    CHECK(thread_create(&t1, &p) == 1, "t1 created");
    CHECK(thread_create(&t2, &p) == 1, "t2 created");
    CHECK(thread_create(&t3, &p) == 1, "t3 created");
    CHECK(p.thread_count == 3, "owner counts three live threads");
    CHECK(proc_list_len(&p) == 3, "all three threads are on the owner's thread list");

    thread_exit(&t2); /* terminate the MIDDLE thread — exercises list integrity */

    CHECK(t2.state == THREAD_TERMINATED, "exited thread is TERMINATED");
    CHECK(p.thread_count == 2, "thread_count is decremented by thread_exit");
    CHECK(proc_list_contains(&p, &t2),
          "a TERMINATED thread REMAINS on the owner's list (zombie) — the property "
          "process_teardown() relies on to find and free it later");
    CHECK(proc_list_len(&p) == 3,
          "the list still links all three nodes after the exit (no premature unlink)");

    thread_exit(&t1);
    thread_exit(&t3);
    CHECK(proc_list_len(&p) == 3,
          "after all three exit, every node is still reachable for teardown to free");
    CHECK(p.thread_count == 0, "thread_count reflects that no thread is live");
}

/*
 * Replicates process_teardown()'s per-thread reclaim loop EXACTLY (save
 * proc_next, thread_destroy the kernel stack, free the thread-struct page) and
 * asserts the page accounting returns to baseline. A separate PMM page stands in
 * for the struct-backing page (see the file header for why the real struct can't
 * be PMM-backed on the host); the two-pages-per-thread arithmetic is identical.
 */
static void test_teardown_arithmetic_is_balanced(int num_threads)
{
    printf("\n-- teardown arithmetic: %d thread(s), kernel stack + struct page each, zero leak --\n",
           num_threads);

    struct limine_memmap_entry entries[] = {
        { .base = 0x1000, .length = 0x40000, .type = LIMINE_MEMMAP_USABLE }, /* 64 pages */
    };
    pmm_init(build_memmap(entries, 1));

    struct process p;
    process_init(&p, "owner");

    uint64_t baseline = pmm_free_pages();

    /* Per real spawn.c: one PMM page for the thread struct's backing store, plus
     * thread_create()'s one-page kernel stack = two PMM pages per thread. */
    struct thread threads[8];
    void *struct_pages[8];
    for (int i = 0; i < num_threads; i++) {
        struct_pages[i] = physical_page_alloc();          /* stands in for the struct page */
        CHECK(struct_pages[i] != NULL, "struct-backing page allocated");
        CHECK(thread_create(&threads[i], &p) == 1, "thread_create allocates a kernel stack");
    }

    CHECK(pmm_free_pages() == baseline - (uint64_t)(2 * num_threads),
          "exactly two pages consumed per thread (kernel stack + struct page)");

    /* Terminate every thread (zombies retained on the list, per the test above). */
    for (int i = 0; i < num_threads; i++) thread_exit(&threads[i]);

    /* process_teardown()'s exact loop, over the zombie list. Because a separate
     * host array holds the structs, we free the matching stand-in struct page
     * rather than pmm_virt_to_phys(t); the real kernel frees the struct's own
     * page here. Walk the real p->threads to prove the list is fully traversable. */
    int walked = 0;
    for (struct thread *t = p.threads; t != NULL; ) {
        struct thread *next = t->proc_next;
        thread_destroy(t);                 /* frees the kernel stack (real function) */
        walked++;
        t = next;
    }
    for (int i = 0; i < num_threads; i++) physical_page_free(struct_pages[i]); /* struct pages */

    CHECK(walked == num_threads,
          "teardown walk visited every zombie thread on the list");
    CHECK(pmm_free_pages() == baseline,
          "after teardown, PMM free-page count is back to the exact baseline (zero leak)");
}

/* Guard: destroying then re-tearing-down must not double-free (matches the
 * PMM's tolerant contract and thread_destroy()'s own idempotence). */
static void test_teardown_is_idempotent(void)
{
    printf("\n-- teardown: a second pass over already-freed threads does not double-free --\n");

    struct limine_memmap_entry entries[] = {
        { .base = 0x1000, .length = 0x8000, .type = LIMINE_MEMMAP_USABLE }, /* 8 pages */
    };
    pmm_init(build_memmap(entries, 1));

    struct process p;
    process_init(&p, "owner");

    uint64_t baseline = pmm_free_pages();

    struct thread t;
    void *struct_page = physical_page_alloc();
    thread_create(&t, &p);
    thread_exit(&t);

    thread_destroy(&t);
    physical_page_free(struct_page);
    uint64_t after_first = pmm_free_pages();
    CHECK(after_first == baseline, "first teardown returns to baseline");

    thread_destroy(&t);              /* redundant */
    physical_page_free(struct_page); /* redundant free of the same page */
    CHECK(pmm_free_pages() == baseline,
          "a redundant second teardown is a no-op — no double-free inflates free_pages");
}

int main(void)
{
    test_thread_exit_retains_thread_as_zombie();
    test_teardown_arithmetic_is_balanced(1);
    test_teardown_arithmetic_is_balanced(3);
    test_teardown_arithmetic_is_balanced(8);
    test_teardown_is_idempotent();

    printf("\n=== %d/%d tests passed ===\n", tests_run - tests_failed, tests_run);
    return tests_failed == 0 ? 0 : 1;
}
