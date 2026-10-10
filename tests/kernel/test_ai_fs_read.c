/*
 * tests/kernel/test_ai_fs_read.c
 *
 * Item 1c proof: run the REAL ai_h_fs_read() (user/ai_exec.c) under ASan/UBSan.
 * It reads a whole file via internal_read()->sc(SC_FILE_*), then slices out one
 * <=READ_TEXT_MAX window and appends "[bytes OFF..END of TOTAL]". We link a
 * byte-exact in-memory stand-in for the SC_FILE_* opcodes so the actual handler
 * code runs — this tests the shipping windowing/offset/paging logic, not a copy.
 *
 * Build:
 *   gcc -Wall -Wextra -DHOST_TEST -fsanitize=address,undefined -Ikernel/include \
 *       -o build/test_ai_fs_read tests/kernel/test_ai_fs_read.c \
 *       user/ai_exec.c user/ai_ast.c kernel/security/capability.c
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "../../user/ai_tools.h"

#define SC_FILE_OPEN  12u
#define SC_FILE_READ  13u
#define SC_FILE_CLOSE 15u
#define O_RDONLY      0x01u
#define READ_TEXT_MAX 200u   /* == AI_POLICY_READ_MAX_BYTES, mirrored for the oracle */

int ai_h_fs_read(const ai_arg_t *a, ai_result_t *r);

/* Link stand-ins for the OTHER handlers' dependencies. ai_exec.c is one TU, so
 * linking it pulls in symbols used by handlers we never call here. Trivial stubs
 * satisfy the linker; none of them run in this test (only fs.read is invoked). */
long obs_poll(void)                 { return 0; }
long ctx_push_observation(void)     { return 0; }
long vision_detect_changes(void)    { return 0; }
long ctx_push_vision(void)          { return 0; }
long vision_snapshot(void)          { return 0; }
long ctx_get_summary(void)          { return 0; }
long tool_exec(void)                { return -1; }
long tool_wait(void)                { return -1; }
/* web.fetch's HOST_TEST network seam — ai_exec.c references it; fs.read never calls it. */
int web_fetch_raw(const char *host, const char *path, char *out, int cap)
{ (void)host;(void)path;(void)out;(void)cap; return -1; }

/* ---- the in-memory "file" the handler will really read through sc() ---------- */
static const uint8_t *g_file;
static uint32_t       g_file_len;
static uint32_t       g_pos;      /* current fd offset: SC_FILE_READ has no seek  */
static int            g_open;

int64_t sc(uint64_t n, uint64_t a, uint64_t b, uint64_t c)
{
    switch (n) {
    case SC_FILE_OPEN:
        (void)a; if (b != O_RDONLY) { return -1; }
        g_pos = 0u; g_open = 1; return 3;                 /* fd */
    case SC_FILE_READ: {
        if (!g_open) { return -1; }
        uint8_t *dst = (uint8_t *)(uintptr_t)b;
        uint32_t ask = (uint32_t)c;
        uint32_t left = g_file_len - g_pos;
        uint32_t give = ask < left ? ask : left;
        memcpy(dst, g_file + g_pos, give);
        g_pos += give;
        return (int64_t)give;
    }
    case SC_FILE_CLOSE:
        (void)a; g_open = 0; return 0;
    default:
        return -1;
    }
}

/* ---- independent oracle: what the windowed contract must produce -------------- */
static int printable_ok(uint8_t c)
{
    return (c >= 0x20u && c <= 0x7Eu) || c == 0x09u || c == 0x0Au;
}

static void expected(const uint8_t *data, uint32_t total, uint32_t offset, char *out)
{
    uint32_t off = offset > total ? total : offset;
    uint32_t window = total - off;
    if (window > READ_TEXT_MAX) { window = READ_TEXT_MAX; }
    uint32_t end = off + window;
    uint32_t subst = 0u;
    char *p = out;
    for (uint32_t i = off; i < end; i++) {
        uint8_t ch = data[i];
        if (printable_ok(ch)) { *p++ = (char)ch; }
        else { *p++ = '.'; subst++; }
    }
    if (total == 0u) { p += sprintf(p, "(empty file)"); }
    else if (window == 0u) { p += sprintf(p, "(no bytes at that offset)"); }
    p += sprintf(p, " [bytes %u..%u of %u", off, end, total);
    if (subst) { p += sprintf(p, ", %u non-ascii as '.'", subst); }
    *p++ = ']'; *p = 0;
}

static int fails = 0, checks = 0;
static void check(int cond, const char *msg)
{
    checks++;
    printf("%s: %s\n", cond ? "PASS" : "FAIL", msg);
    if (!cond) { fails++; }
}

static void run(const uint8_t *data, uint32_t len, uint32_t off, const char *msg,
                ai_result_t *out)
{
    g_file = data; g_file_len = len;
    ai_arg_t a[2];
    memset(a, 0, sizeof(a));
    strcpy(a[0].s, "/T.TXT"); a[0].type = AI_T_PATH;
    a[1].u = off;             a[1].type = AI_T_U64;

    ai_result_t r;
    int e = ai_h_fs_read(a, &r);
    char want[512];
    expected(data, len, off, want);
    int ok = (e == AI_E_OK) && (r.err == AI_E_OK) &&
             (strcmp(r.out, want) == 0) && (r.n_out == strlen(r.out));
    if (!ok) {
        printf("   out=%s\n   want=%s (e=%d err=%d n_out=%u)\n",
               r.out, want, e, r.err, (unsigned)r.n_out);
    }
    check(ok, msg);
    if (out) { *out = r; }
}

int main(void)
{
    /* 250 printable bytes: past READ_TEXT_MAX, so it needs two windows. */
    static uint8_t big[250];
    for (uint32_t i = 0; i < sizeof(big); i++) { big[i] = (uint8_t)(0x20u + (i % 0x5Fu)); }

    ai_result_t w0, w1;
    run(big, sizeof(big), 0u,   "fs.read big @0   -> first 200B window + '..200 of 250'", &w0);
    run(big, sizeof(big), 200u, "fs.read big @200 -> tail 50B window + '..250 of 250'",  &w1);

    /* Paging reassembly: strip each window's " [bytes ...]" note, concatenate,
     * and require the 250 real bytes back. This is the whole point of 1c. */
    char *n0 = strstr(w0.out, " [bytes ");
    char *n1 = strstr(w1.out, " [bytes ");
    char joined[600] = {0};
    if (n0 && n1) {
        size_t l0 = (size_t)(n0 - w0.out), l1 = (size_t)(n1 - w1.out);
        memcpy(joined, w0.out, l0);
        memcpy(joined + l0, w1.out, l1);
        joined[l0 + l1] = 0;
    }
    check(n0 && n1 && strlen(joined) == sizeof(big) &&
          memcmp(joined, big, sizeof(big)) == 0,
          "paging: two windows reassemble to the exact 250 bytes");
    check(strstr(w0.out, "[bytes 0..200 of 250]") != NULL,
          "paging note @0 says more remains (END 200 != TOTAL 250)");
    check(strstr(w1.out, "[bytes 200..250 of 250]") != NULL,
          "paging note @200 says done (END == TOTAL)");

    /* A real newline survives into the window (item 1a/1c contract). */
    const uint8_t nl[] = "line one\nline two\n";
    run(nl, (uint32_t)sizeof(nl) - 1u, 0u, "fs.read newline file: \\n passes through", NULL);
    { ai_result_t r; run(nl, sizeof(nl) - 1u, 0u, "newline present in output", &r);
      check(strchr(r.out, '\n') != NULL, "output actually contains a 0x0A byte"); }

    /* Non-ascii control byte becomes '.', and the count is reported. */
    const uint8_t bin[] = {'a', 0x00, 'b', 0x01, 'c'};
    run(bin, sizeof(bin), 0u, "fs.read binary: control bytes -> '.', counted", NULL);

    /* Edges: offset past EOF, and a genuinely empty file. */
    run(big, sizeof(big), 999u, "fs.read big @999 (past EOF) -> '(no bytes at that offset)'", NULL);
    run((const uint8_t *)"", 0u, 0u, "fs.read empty file -> '(empty file) [bytes 0..0 of 0]'", NULL);

    printf("\n%d checks, %d failed\n", checks, fails);
    if (!fails) { printf("test_ai_fs_read: ALL PASS\n"); }
    return fails ? 1 : 0;
}
