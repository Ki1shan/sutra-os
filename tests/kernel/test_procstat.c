/*
 * tests/kernel/test_procstat.c
 *
 * v0.8 Phase 7, step 7. The arithmetic behind SYS_PROC_STAT.
 *
 * WHY THIS TEST IS NOT OPTIONAL
 * -----------------------------
 * procstat_fill() produces the numbers the AI is told about the machine it runs on.
 * Under the standing rule that SUTRA must never invent process state, "the process
 * table report is correct" is a claim that has to be machine-checked, not asserted
 * in a comment — a wrong tick sum or a state derived from stale bookkeeping is a
 * lie the model would then reason from and report to the user as fact.
 *
 * Everything here runs against the REAL kernel code: real process.c/thread.c build
 * the processes and threads, real thread_exit() makes the zombies, and the real
 * procstat.c does the aggregation. Nothing about a process is mocked.
 *
 * Sanitizers are ON in the Makefile for this binary specifically because the record
 * is copied to userspace: ASan/UBSan turn "no field and no name byte is left
 * uninitialised" from an intention into a checked fact.
 *
 * Build/run (in the Makefile `test` target):
 *   gcc -Wall -Wextra -DHOST_TEST -fsanitize=address,undefined -Ikernel/include \
 *       -o build/test_procstat tests/kernel/test_procstat.c \
 *       kernel/proc/procstat.c kernel/proc/process.c kernel/proc/thread.c \
 *       kernel/mm/pmm.c tests/kernel/mock_spinlock.c
 *   build/test_procstat
 */

#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "../../kernel/include/limine.h"
#include "../../kernel/mm/pmm.h"
#include "../../kernel/proc/process.h"
#include "../../kernel/proc/thread.h"
#include "../../kernel/proc/procstat.h"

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

/* Same fabricated-memmap pattern as test_pmm.c / test_process_reap.c: thread_create
 * allocates a real kernel stack from the real PMM. */
static struct limine_memmap_response *build_memmap(struct limine_memmap_entry *e,
                                                  uint64_t count)
{
    static struct limine_memmap_entry *ptrs[16];
    static struct limine_memmap_response resp;
    for (uint64_t i = 0; i < count; i++) ptrs[i] = &e[i];
    resp.revision = 0;
    resp.entry_count = count;
    resp.entries = ptrs;
    return &resp;
}

static void pmm_fresh(void)
{
    static struct limine_memmap_entry entries[1];
    entries[0].base = 0x1000;
    entries[0].length = 0x20000;      /* 32 pages — plenty for these threads */
    entries[0].type = LIMINE_MEMMAP_USABLE;
    pmm_init(build_memmap(entries, 1));
}

/* ---------------------------------------------------------------- layout ---- */

static void test_record_layout(void)
{
    printf("\n-- the record layout userspace strides with --\n");

    CHECK(sizeof(struct proc_stat_rec) == PROC_STAT_REC_SIZE,
          "sizeof(struct proc_stat_rec) == PROC_STAT_REC_SIZE (56)");
    CHECK(PROC_STAT_REC_SIZE % 8 == 0,
          "the record is a multiple of 8 bytes: an array of them needs no padding");
    CHECK(sizeof(struct proc_stat_rec) ==
              4 * sizeof(uint64_t) + 2 * sizeof(uint32_t) + PROC_NAME_MAX,
          "the record has no padding holes (sum of fields == sizeof)");
    /* The offsets are the ABI. user/ai_exec.c reads this array with these strides,
     * so a reordered field must break the build here, not silently misreport. */
    CHECK(offsetof(struct proc_stat_rec, pid) == 0, "pid is first (offset 0)");
    CHECK(offsetof(struct proc_stat_rec, ticks) == 8, "ticks at offset 8");
    CHECK(offsetof(struct proc_stat_rec, caps) == 16, "caps at offset 16");
    CHECK(offsetof(struct proc_stat_rec, threads_live) == 24,
          "threads_live at offset 24");
    CHECK(offsetof(struct proc_stat_rec, state) == 32, "state at offset 32");
    CHECK(offsetof(struct proc_stat_rec, threads_total) == 36,
          "threads_total at offset 36");
    CHECK(offsetof(struct proc_stat_rec, name) == 40, "name at offset 40");
    CHECK(PROC_NAME_MAX == 16, "PROC_NAME_MAX is 16: the name field's width is ABI too");

    /* The STATE NUMBERS are ABI in exactly the same way the offsets are. Every check
     * above this point compares symbol to symbol, which would still pass if the enum
     * were renumbered — and user/ai_exec.c's state_tag() maps these integers to the
     * words the model is shown, with no kernel header in ring 3 to keep it honest.
     * Renumbering without noticing would relabel a blocked process "ready" to the AI
     * while every symbolic test kept passing, so the numbers are pinned here. */
    CHECK(PROC_STATE_EMPTY   == 0, "PROC_STATE_EMPTY == 0 (ai_exec state_tag \"new\")");
    CHECK(PROC_STATE_RUNNING == 1, "PROC_STATE_RUNNING == 1 (\"run\")");
    CHECK(PROC_STATE_READY   == 2, "PROC_STATE_READY == 2 (\"ready\")");
    CHECK(PROC_STATE_BLOCKED == 3, "PROC_STATE_BLOCKED == 3 (\"blocked\")");
    CHECK(PROC_STATE_ZOMBIE  == 4, "PROC_STATE_ZOMBIE == 4 (\"zombie\")");
}

/* -------------------------------------------------------------- defensive --- */

static void test_defensive_inputs(void)
{
    printf("\n-- a record is fully defined even when there is nothing to report --\n");

    /* NULL out must not crash (ASan would catch a write). */
    procstat_fill(NULL, NULL);
    CHECK(1, "procstat_fill(NULL, NULL) is a no-op, not a fault");

    /* Poison the whole record, then fill it from a NULL process: every byte must
     * have been overwritten. This is the property that stops syscall.c's REUSED
     * static staging array from leaking a previous caller's bytes to userspace. */
    struct proc_stat_rec r;
    memset(&r, 0xAB, sizeof(r));
    procstat_fill(&r, NULL);

    const unsigned char *raw = (const unsigned char *)&r;
    int poison_left = 0;
    for (unsigned i = 0; i < sizeof(r); i++) {
        if (raw[i] == 0xAB) { poison_left = 1; break; }
    }
    CHECK(!poison_left, "no poison byte survives: every byte copied out was written");
    CHECK(r.state == PROC_STATE_EMPTY && r.pid == 0 && r.ticks == 0 &&
          r.threads_live == 0 && r.threads_total == 0 && r.name[0] == '\0',
          "a NULL process yields an all-zero PROC_STATE_EMPTY row");
}

static void test_short_name_leaves_no_tail(void)
{
    printf("\n-- a short name does not expose the buffer's previous contents --\n");

    pmm_fresh();
    struct process a, b;
    process_init(&a, "/VERYLONGNAME.ELF");   /* longer than PROC_NAME_MAX: truncated */
    process_init(&b, "/X");                  /* two characters                       */

    struct proc_stat_rec r;
    memset(&r, 0x5A, sizeof(r));
    procstat_fill(&r, &a);
    CHECK(strlen(r.name) == PROC_NAME_MAX - 1,
          "an over-long name is truncated to PROC_NAME_MAX-1 and stays terminated");
    CHECK(strncmp(r.name, "/VERYLONGNAME.E", 15) == 0,
          "the truncated name is the real prefix, not a placeholder");

    procstat_fill(&r, &b);   /* same record, now a SHORT name */
    CHECK(strcmp(r.name, "/X") == 0, "the short name is exact");
    int tail_clean = 1;
    for (unsigned i = 3; i < PROC_NAME_MAX; i++) {
        if (r.name[i] != '\0') { tail_clean = 0; break; }
    }
    CHECK(tail_clean, "the name tail is zeroed: no bytes of the previous name remain");
}

static void test_name_is_copied_not_aliased(void)
{
    printf("\n-- the process name survives its source buffer (the Phase 7 root fix) --\n");

    pmm_fresh();
    struct process p;
    char caller_buf[32];
    strcpy(caller_buf, "/AI_SVC.ELF");
    process_init(&p, caller_buf);

    /* Simulate what sys_spawn really does: its `char path[128]` is a STACK buffer
     * that is gone the moment the syscall returns. Scribbling over it here is the
     * host-visible equivalent. Before this phase, p.name aliased it and this test
     * would report the garbage. */
    memset(caller_buf, 'Z', sizeof(caller_buf) - 1);
    caller_buf[sizeof(caller_buf) - 1] = '\0';

    struct proc_stat_rec r;
    procstat_fill(&r, &p);
    CHECK(strcmp(r.name, "/AI_SVC.ELF") == 0,
          "the reported name is the COPY, unaffected by the caller's buffer dying");
}

/* ------------------------------------------------------------ aggregation --- */

static void test_state_derivation(void)
{
    printf("\n-- process state is derived from the real thread states, by priority --\n");

    pmm_fresh();
    struct process p;
    process_init(&p, "/INIT.ELF");
    p.caps = 0xFFu;

    struct proc_stat_rec r;

    procstat_fill(&r, &p);
    CHECK(r.state == PROC_STATE_EMPTY && r.threads_total == 0,
          "no threads linked yet -> PROC_STATE_EMPTY (not RUNNING, not ZOMBIE)");
    CHECK(r.pid == p.id && r.caps == 0xFFu,
          "pid and the REAL held capability bitmask are reported verbatim");

    struct thread t1, t2, t3;
    CHECK(thread_create(&t1, &p) == 1, "t1 created");
    CHECK(thread_create(&t2, &p) == 1, "t2 created");
    CHECK(thread_create(&t3, &p) == 1, "t3 created");

    /* thread_init leaves every thread THREAD_READY. */
    procstat_fill(&r, &p);
    CHECK(r.state == PROC_STATE_READY, "all READY -> PROC_STATE_READY");
    CHECK(r.threads_live == 3 && r.threads_total == 3, "three live, three total");

    t2.state = THREAD_BLOCKED;
    procstat_fill(&r, &p);
    CHECK(r.state == PROC_STATE_READY,
          "one BLOCKED among READY threads is still READY (ready outranks blocked)");

    t1.state = THREAD_BLOCKED;
    t3.state = THREAD_BLOCKED;
    procstat_fill(&r, &p);
    CHECK(r.state == PROC_STATE_BLOCKED, "every thread BLOCKED -> PROC_STATE_BLOCKED");
    CHECK(r.threads_live == 3, "blocked threads are LIVE, not zombies");

    t3.state = THREAD_RUNNING;
    procstat_fill(&r, &p);
    CHECK(r.state == PROC_STATE_RUNNING,
          "one RUNNING thread makes the process RUNNING, whatever the others do");

    /* Now terminate them for real, through the real thread_exit(). */
    t1.state = THREAD_BLOCKED;
    t3.state = THREAD_READY;
    thread_exit(&t1);
    thread_exit(&t2);
    procstat_fill(&r, &p);
    CHECK(r.state == PROC_STATE_READY, "one surviving READY thread keeps it READY");
    CHECK(r.threads_live == 1, "terminated threads are not counted live");
    CHECK(r.threads_total == 3,
          "but they are still counted in threads_total: zombies stay linked");

    thread_exit(&t3);
    procstat_fill(&r, &p);
    CHECK(r.state == PROC_STATE_ZOMBIE, "every thread TERMINATED -> PROC_STATE_ZOMBIE");
    CHECK(r.threads_live == 0 && r.threads_total == 3,
          "zero live, three total: the honest description of a reapable process");
}

static void test_tick_summing(void)
{
    printf("\n-- CPU time is the real sum of per-thread ticks, zombies included --\n");

    pmm_fresh();
    struct process p;
    process_init(&p, "/BUILD.ELF");

    struct thread t1, t2;
    CHECK(thread_create(&t1, &p) == 1, "t1 created");
    CHECK(thread_create(&t2, &p) == 1, "t2 created");

    struct proc_stat_rec r;
    procstat_fill(&r, &p);
    CHECK(r.ticks == 0,
          "a process that has not been preempted reports 0 ticks, not an estimate");

    /* Exactly what timer_preempt_decide_core() does to the thread it interrupted. */
    for (int i = 0; i < 7; i++)  t1.ticks++;
    for (int i = 0; i < 11; i++) t2.ticks++;

    procstat_fill(&r, &p);
    CHECK(r.ticks == 18, "ticks is the sum across all owned threads (7 + 11)");

    thread_exit(&t2);
    procstat_fill(&r, &p);
    CHECK(r.ticks == 18,
          "a terminated thread's CPU time is still counted: it really was spent");
    CHECK(r.threads_live == 1, "...while it no longer counts as a live thread");
}

static void test_two_processes_do_not_bleed(void)
{
    printf("\n-- one process's report never picks up another's threads --\n");

    pmm_fresh();
    struct process a, b;
    process_init(&a, "/A.ELF");
    process_init(&b, "/B.ELF");
    CHECK(b.id != a.id, "the two processes have distinct pids");

    struct thread ta, tb1, tb2;
    CHECK(thread_create(&ta, &a) == 1, "a gets one thread");
    CHECK(thread_create(&tb1, &b) == 1, "b gets two threads (1/2)");
    CHECK(thread_create(&tb2, &b) == 1, "b gets two threads (2/2)");
    ta.ticks = 5;
    tb1.ticks = 1;
    tb2.ticks = 2;

    struct proc_stat_rec ra, rb;
    procstat_fill(&ra, &a);
    procstat_fill(&rb, &b);

    CHECK(ra.threads_total == 1 && ra.ticks == 5, "a reports only its own thread");
    CHECK(rb.threads_total == 2 && rb.ticks == 3, "b reports only its own two");
    CHECK(strcmp(ra.name, "/A.ELF") == 0 && strcmp(rb.name, "/B.ELF") == 0,
          "each record carries its own name");
}

int main(void)
{
    printf("=== v0.8 Phase 7: SYS_PROC_STAT arithmetic (procstat_fill) ===\n");

    test_record_layout();
    test_defensive_inputs();
    test_short_name_leaves_no_tail();
    test_name_is_copied_not_aliased();
    test_state_derivation();
    test_tick_summing();
    test_two_processes_do_not_bleed();

    printf("\n=== %d/%d checks passed ===\n", tests_run - tests_failed, tests_run);
    if (tests_failed) {
        printf("RESULT: FAIL (%d)\n", tests_failed);
        return 1;
    }
    printf("RESULT: PASS\n");
    return 0;
}
