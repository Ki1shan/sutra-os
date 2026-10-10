/*
 * tests/kernel/test_ai_fs_glob_grep.c
 *
 * Item 3 proof: run the REAL ai_h_fs_glob() and ai_h_fs_grep() (user/ai_exec.c)
 * under ASan/UBSan. We link byte-exact in-memory stand-ins for SC_DIR_LIST (the
 * directory names glob filters) and SC_FILE_* (the file bytes grep scans), so the
 * ACTUAL shipping handler logic runs — the wildcard matcher, the substring scan,
 * the match paging — not a copy.
 *
 * Build:
 *   gcc -Wall -Wextra -DHOST_TEST -fsanitize=address,undefined -Ikernel/include \
 *       -o build/test_ai_fs_glob_grep tests/kernel/test_ai_fs_glob_grep.c \
 *       user/ai_exec.c user/ai_ast.c kernel/security/capability.c
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "../../user/ai_tools.h"

#define SC_FILE_OPEN  12u
#define SC_FILE_READ  13u
#define SC_FILE_CLOSE 15u
#define SC_DIR_LIST   20u
#define O_RDONLY      0x01u

int ai_h_fs_glob(const ai_arg_t *a, ai_result_t *r);
int ai_h_fs_grep(const ai_arg_t *a, ai_result_t *r);

/* Other handlers' deps: ai_exec.c is one TU, so its link pulls these in even
 * though only glob/grep are invoked here. Trivial stubs; none of them run. */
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

/* ---- in-memory backing the handlers really read through sc() ---------------- */
static const char *g_names;      /* NUL-separated dir entries (SC_DIR_LIST)      */
static uint32_t    g_names_len;
static const uint8_t *g_file;    /* file bytes (SC_FILE_*)                       */
static uint32_t    g_file_len;
static uint32_t    g_pos;
static int         g_open;

int64_t sc(uint64_t n, uint64_t a, uint64_t b, uint64_t c)
{
    switch (n) {
    case SC_DIR_LIST: {
        (void)a;
        uint8_t *dst = (uint8_t *)(uintptr_t)b;
        uint32_t cap = (uint32_t)c;
        uint32_t give = g_names_len < cap ? g_names_len : cap;
        memcpy(dst, g_names, give);
        return (int64_t)give;
    }
    case SC_FILE_OPEN:
        (void)a; if (b != O_RDONLY) { return -1; }
        g_pos = 0u; g_open = 1; return 3;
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

static int fails = 0, checks = 0;
static void check(int cond, const char *msg)
{
    checks++;
    printf("%s: %s\n", cond ? "PASS" : "FAIL", msg);
    if (!cond) { fails++; }
}

/* ---- fs.glob driver ---------------------------------------------------------- */
static ai_result_t glob(const char *names, uint32_t names_len, const char *pat)
{
    g_names = names; g_names_len = names_len;
    ai_arg_t a[2];
    memset(a, 0, sizeof(a));
    strcpy(a[0].s, "/");   a[0].type = AI_T_STR; a[0].len = 1u;
    strcpy(a[1].s, pat);   a[1].type = AI_T_STR; a[1].len = (uint32_t)strlen(pat);
    ai_result_t r;
    int e = ai_h_fs_glob(a, &r);
    if (e != AI_E_OK && r.err != AI_E_OK) { /* leave for caller to inspect */ }
    return r;
}

/* ---- fs.grep driver ---------------------------------------------------------- */
static ai_result_t grep(const uint8_t *data, uint32_t len,
                        const char *needle, uint64_t start)
{
    g_file = data; g_file_len = len;
    ai_arg_t a[3];
    memset(a, 0, sizeof(a));
    strcpy(a[0].s, "/T.TXT"); a[0].type = AI_T_PATH;
    strcpy(a[1].s, needle);   a[1].type = AI_T_STR; a[1].len = (uint32_t)strlen(needle);
    a[2].u = start;           a[2].type = AI_T_U64;
    ai_result_t r;
    (void)ai_h_fs_grep(a, &r);
    return r;
}

int main(void)
{
    /* ---------------- fs.glob ------------------------------------------------ */
    /* SC_DIR_LIST hands back NUL-separated FAT16 8.3 names, upper-case. */
    static const char names[] =
        "MAIN.C\0UTIL.C\0MAIN.H\0README.MD\0NOTES.TXT\0KERNEL.ELF\0";
    uint32_t nl = (uint32_t)sizeof(names) - 1u;   /* keep the trailing NUL run    */

    ai_result_t g;
    g = glob(names, nl, "*.C");
    check(strstr(g.out, "matches=2") && strstr(g.out, " MAIN.C") &&
          strstr(g.out, " UTIL.C") && !strstr(g.out, "MAIN.H"),
          "glob '*.C' -> exactly MAIN.C and UTIL.C");
    if (fails) printf("   out=%s\n", g.out);

    g = glob(names, nl, "*.c");   /* lower-case pattern must still hit .C names   */
    check(strstr(g.out, "matches=2") != NULL,
          "glob is ASCII case-insensitive ('*.c' matches '.C')");

    g = glob(names, nl, "MAIN.?");
    check(strstr(g.out, "matches=2") && strstr(g.out, " MAIN.C") &&
          strstr(g.out, " MAIN.H"),
          "glob 'MAIN.?' -> MAIN.C and MAIN.H ('?' is one char)");

    g = glob(names, nl, "*");
    check(strstr(g.out, "matches=6") != NULL, "glob '*' matches every entry");

    g = glob(names, nl, "*.XYZ");
    check(strstr(g.out, "matches=0") && strstr(g.out, "no names match"),
          "glob with no hits -> matches=0, says so");

    g = glob(names, nl, "MAIN.C");
    check(strstr(g.out, "matches=1") != NULL, "glob exact name -> one match");

    /* ---------------- fs.grep ------------------------------------------------ */
    static const uint8_t src[] =
        "int main(void) {\n"       /* L1: has "int"          */
        "    int x = 0;\n"         /* L2: has "int"          */
        "    return x;\n"          /* L3: no                 */
        "}\n"                      /* L4: no                 */
        "int helper(void);\n";     /* L5: has "int"          */
    uint32_t sl = (uint32_t)sizeof(src) - 1u;

    ai_result_t r = grep(src, sl, "int", 0u);
    check(strstr(r.out, "matches=3") != NULL, "grep 'int' -> 3 matching lines");
    check(strstr(r.out, "L1: ") && strstr(r.out, "L2: ") && strstr(r.out, "L5: "),
          "grep reports the real 1-based line numbers (1,2,5)");
    check(strstr(r.out, "[matches 0..3 of 3]") != NULL,
          "grep paging note: START..SHOWN of TOTAL, all shown");
    if (fails) printf("   out=%s\n", r.out);

    /* paging: from match index 1, first match is skipped. */
    r = grep(src, sl, "int", 1u);
    check(strstr(r.out, "matches=3") && !strstr(r.out, "L1: ") &&
          strstr(r.out, "L2: ") && strstr(r.out, "[matches 1..3 of 3]"),
          "grep start=1 pages past the first match, TOTAL still honest");

    /* start beyond the end: no lines, note pins START at TOTAL (done). */
    r = grep(src, sl, "int", 9u);
    check(strstr(r.out, "[matches 3..3 of 3]") != NULL,
          "grep start past end -> START clamped to TOTAL (nothing more)");

    r = grep(src, sl, "return", 0u);
    check(strstr(r.out, "matches=1") && strstr(r.out, "L3: "),
          "grep unique needle -> the one right line");

    r = grep(src, sl, "nowhere", 0u);
    check(strstr(r.out, "matches=0") && strstr(r.out, "needle not found"),
          "grep miss -> matches=0, says so");

    /* substring must be found mid-line, not only at a line start. */
    r = grep(src, sl, "helper", 0u);
    check(strstr(r.out, "matches=1") && strstr(r.out, "L5: "),
          "grep matches a substring anywhere in the line");

    /* non-text byte in a matched line shows as '.', not raw. */
    static const uint8_t bin[] = { 'f','o','o', 0x01, 'b','a','r', '\n' };
    r = grep(bin, (uint32_t)sizeof(bin), "foo", 0u);
    check(strstr(r.out, "matches=1") && strstr(r.out, "foo.bar") &&
          strchr(r.out, 0x01) == NULL,
          "grep filters a control byte in the shown line to '.'");

    /* empty needle is rejected, not treated as "matches everything". */
    r = grep(src, sl, "", 0u);
    check(r.err == AI_E_INVAL, "grep empty needle -> AI_E_INVAL");

    printf("\n%d checks, %d failed\n", checks, fails);
    if (!fails) { printf("test_ai_fs_glob_grep: ALL PASS\n"); }
    return fails ? 1 : 0;
}
