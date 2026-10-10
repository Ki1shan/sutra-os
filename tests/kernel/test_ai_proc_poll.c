/*
 * tests/kernel/test_ai_proc_poll.c
 *
 * Item 4 proof: run the REAL ai_h_proc_poll() (user/ai_exec.c) under ASan/UBSan.
 * We link a byte-exact in-memory stand-in for SC_PROC_STAT (the process-table
 * syscall system.inspect also reads), so the ACTUAL shipping handler runs — the
 * record scan, the pid match, the state classification, the table-full honesty —
 * not a copy. poll is non-blocking and never reaps, so no wait path is involved.
 *
 * Build:
 *   gcc -Wall -Wextra -DHOST_TEST -fsanitize=address,undefined -Ikernel/include \
 *       -o build/test_ai_proc_poll tests/kernel/test_ai_proc_poll.c \
 *       user/ai_exec.c user/ai_ast.c kernel/security/capability.c
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "../../user/ai_tools.h"

#define SC_PROC_STAT 19u

/* Record layout mirrored from ai_exec.c (which mirrors kernel/proc/procstat.h). */
#define REC_SIZE      56u
#define REC_MAX        8u
#define REC_OFF_STATE 32u

int ai_h_proc_poll(const ai_arg_t *a, ai_result_t *r);

/* Other handlers' deps: ai_exec.c is one TU, so its link pulls these in even
 * though only proc_poll is invoked here. Trivial stubs; none of them run. */
long obs_poll(void)                 { return 0; }
long ctx_push_observation(void)     { return 0; }
long vision_detect_changes(void)    { return 0; }
long ctx_push_vision(void)          { return 0; }
long vision_snapshot(void)          { return 0; }
long ctx_get_summary(void)          { return 0; }
long tool_exec(void)                { return -1; }
long tool_wait(void)                { return -1; }
int web_fetch_raw(const char *host, const char *path, char *out, int cap)
{ (void)host;(void)path;(void)out;(void)cap; return -1; }

/* ---- in-memory process table the handler really reads through sc() ---------- */
static uint8_t g_recs[REC_MAX * REC_SIZE];
static uint32_t g_nrecs;   /* how many records sc(SC_PROC_STAT) hands back */

static void set_rec(uint32_t idx, uint64_t pid, uint32_t state)
{
    uint8_t *p = &g_recs[idx * REC_SIZE];
    memset(p, 0, REC_SIZE);
    for (int i = 0; i < 8; i++) { p[i] = (uint8_t)(pid >> (8 * i)); }      /* LE pid @0  */
    for (int i = 0; i < 4; i++) { p[REC_OFF_STATE + i] = (uint8_t)(state >> (8 * i)); }
}

int64_t sc(uint64_t n, uint64_t a, uint64_t b, uint64_t c)
{
    (void)c;
    if (n == SC_PROC_STAT) {
        uint8_t *dst = (uint8_t *)(uintptr_t)a;
        uint32_t cap = (uint32_t)b;
        uint32_t bytes = g_nrecs * REC_SIZE;
        uint32_t give = bytes < cap ? bytes : cap;
        memcpy(dst, g_recs, give);
        return (int64_t)give;
    }
    return -1;
}

static int fails = 0, checks = 0;
static void check(int cond, const char *msg)
{
    checks++;
    printf("%s: %s\n", cond ? "PASS" : "FAIL", msg);
    if (!cond) { fails++; }
}

static ai_result_t poll(uint64_t pid)
{
    ai_arg_t a[1];
    memset(a, 0, sizeof(a));
    a[0].u = pid; a[0].type = AI_T_U64;
    ai_result_t r;
    (void)ai_h_proc_poll(a, &r);
    return r;
}

int main(void)
{
    /* Two children: pid 5 running, pid 7 exited-not-reaped (zombie). */
    g_nrecs = 2u;
    set_rec(0, 5u, 1u);   /* PROC_STATE run    */
    set_rec(1, 7u, 4u);   /* PROC_STATE zombie */

    ai_result_t r;
    r = poll(5u);
    check(r.err == AI_E_OK && strstr(r.out, "pid=5") && strstr(r.out, "running") &&
          !strstr(r.out, "exited"),
          "poll(running pid) -> running, not exited");
    if (fails) printf("   out=%s\n", r.out);

    r = poll(7u);
    check(r.err == AI_E_OK && strstr(r.out, "pid=7") && strstr(r.out, "exited") &&
          strstr(r.out, "process.wait"),
          "poll(zombie pid) -> exited, points at process.wait for status");

    r = poll(9u);
    check(r.err == AI_E_OK && strstr(r.out, "pid=9") && strstr(r.out, "not running"),
          "poll(absent pid, table not full) -> not running (reaped or never a child)");

    /* pid ceiling: the kernel tracks pids < 64; anything >= is invalid, not "gone". */
    r = poll(64u);
    check(r.err == AI_E_INVAL, "poll(pid==64) -> AI_E_INVAL (pid ceiling)");
    r = poll(200u);
    check(r.err == AI_E_INVAL, "poll(pid>64) -> AI_E_INVAL");

    /* Table full: every returned slot used, target absent -> honest 'unknown',
     * NEVER a false 'reaped' (the pid may be live past the reported window). */
    g_nrecs = REC_MAX;
    for (uint32_t i = 0; i < REC_MAX; i++) { set_rec(i, i, 1u); }   /* pids 0..7 */
    r = poll(9u);
    check(r.err == AI_E_OK && strstr(r.out, "status unknown") &&
          strstr(r.out, "table full") && !strstr(r.out, "not running"),
          "poll(absent pid, table FULL) -> status unknown, not a false 'reaped'");
    if (fails) printf("   out=%s\n", r.out);

    /* A present pid is still found correctly when the table is full. */
    r = poll(3u);
    check(r.err == AI_E_OK && strstr(r.out, "pid=3") && strstr(r.out, "running"),
          "poll(present pid, table full) -> running");

    printf("\n%d checks, %d failed\n", checks, fails);
    if (!fails) { printf("test_ai_proc_poll: ALL PASS\n"); }
    return fails ? 1 : 0;
}
