/*
 * tests/kernel/test_ai_web_fetch.c
 *
 * Item 2 proof: run the REAL ai_h_web_fetch() (user/ai_exec.c) under ASan/UBSan.
 * The one line that touches the network, web_fetch_raw(), is a HOST_TEST seam we
 * link with a canned in-memory response, so the ACTUAL shipping logic runs:
 * scheme/host/path parse, the one-slot URL cache (offset>0 must NOT re-fetch),
 * and the shared emit_text_window() paging. tls_fetch() itself is proven in QEMU.
 *
 * Build:
 *   gcc -Wall -Wextra -DHOST_TEST -fsanitize=address,undefined -Ikernel/include \
 *       -o build/test_ai_web_fetch tests/kernel/test_ai_web_fetch.c \
 *       user/ai_exec.c user/ai_ast.c kernel/security/capability.c
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "../../user/ai_tools.h"

#define READ_TEXT_MAX 200u   /* == AI_POLICY_READ_MAX_BYTES, mirrored for the oracle */

int ai_h_web_fetch(const ai_arg_t *a, ai_result_t *r);

/* ai_exec.c is one TU; linking it pulls symbols used by handlers we never call. */
int64_t sc(uint64_t n, uint64_t a, uint64_t b, uint64_t c)
{ (void)n;(void)a;(void)b;(void)c; return -1; }
long obs_poll(void)             { return 0; }
long ctx_push_observation(void) { return 0; }
long vision_detect_changes(void){ return 0; }
long ctx_push_vision(void)      { return 0; }
long vision_snapshot(void)      { return 0; }
long ctx_get_summary(void)      { return 0; }
long tool_exec(void)            { return -1; }
long tool_wait(void)            { return -1; }

/* ---- canned network: fills a deterministic body; a generation counter proves
 *      the cache (a re-fetch would change the bytes). g_fail forces failure.  --*/
static int      g_calls;
static uint32_t g_gen;
static int      g_fail;
static uint32_t g_body_len = 250u;

int web_fetch_raw(const char *host, const char *path, char *out, int cap)
{
    (void)host; (void)path;
    g_calls++;
    if (g_fail) { return -113; }                 /* TLS_ERR_CERT: fail-closed */
    g_gen++;
    uint32_t n = g_body_len < (uint32_t)cap - 1u ? g_body_len : (uint32_t)cap - 1u;
    for (uint32_t i = 0; i < n; i++) { out[i] = (char)(0x20u + ((i + g_gen) % 0x5Fu)); }
    out[n] = 0;
    return (int)n;
}

/* ---- independent oracle for emit_text_window over a known buffer ------------- */
static int printable_ok(uint8_t c)
{ return (c >= 0x20u && c <= 0x7Eu) || c == 0x09u || c == 0x0Au; }

static void expected(const uint8_t *data, uint32_t total, uint32_t offset, char *o)
{
    uint32_t off = offset > total ? total : offset;
    uint32_t window = total - off; if (window > READ_TEXT_MAX) { window = READ_TEXT_MAX; }
    uint32_t end = off + window, subst = 0u; char *p = o;
    for (uint32_t i = off; i < end; i++) {
        uint8_t ch = data[i];
        if (printable_ok(ch)) { *p++ = (char)ch; } else { *p++ = '.'; subst++; }
    }
    if (total == 0u) { p += sprintf(p, "(empty file)"); }
    else if (window == 0u) { p += sprintf(p, "(no bytes at that offset)"); }
    p += sprintf(p, " [bytes %u..%u of %u", off, end, total);
    if (subst) { p += sprintf(p, ", %u non-ascii as '.'", subst); }
    *p++ = ']'; *p = 0;
}

static void gen_body(uint8_t *b, uint32_t n, uint32_t gen)
{ for (uint32_t i = 0; i < n; i++) { b[i] = (uint8_t)(0x20u + ((i + gen) % 0x5Fu)); } }

static int fails = 0, checks = 0;
static void check(int cond, const char *msg)
{ checks++; printf("%s: %s\n", cond ? "PASS" : "FAIL", msg); if (!cond) { fails++; } }

static void call(const char *url, uint64_t off, ai_result_t *out)
{
    ai_arg_t a[2]; memset(a, 0, sizeof(a));
    strcpy(a[0].s, url); a[0].type = AI_T_STR;
    a[1].u = off;        a[1].type = AI_T_U64;
    ai_h_web_fetch(a, out);
}

int main(void)
{
    ai_result_t r;

    /* scheme gate: only https:// is accepted, fail-closed otherwise. */
    call("http://example.com/", 0u, &r);
    check(r.err == AI_E_UNSUPPORTED && g_calls == 0, "http:// refused, no fetch attempted");
    call("ftp://example.com/", 0u, &r);
    check(r.err == AI_E_UNSUPPORTED, "ftp:// refused");
    call("example.com", 0u, &r);
    check(r.err == AI_E_UNSUPPORTED, "scheme-less URL refused");
    call("https://", 0u, &r);
    check(r.err == AI_E_INVAL && g_calls == 0, "https:// with empty host refused, no fetch");
    check(g_calls == 0, "no rejected URL ever reached the network");

    /* HTTPS accepted (case-insensitive scheme), and it does exactly one fetch. */
    g_calls = 0; g_gen = 0; g_fail = 0; g_body_len = 250u;
    call("HTTPS://example.com/page", 0u, &r);
    uint8_t body[250]; gen_body(body, 250u, 1u);   /* gen 1 == first fetch */
    char want[512];
    expected(body, 250u, 0u, want);
    check(r.err == AI_E_OK && g_calls == 1 && strcmp(r.out, want) == 0,
          "HTTPS @0 -> first 200B window, one fetch, matches oracle");
    if (r.err != AI_E_OK || strcmp(r.out, want) != 0) {
        printf("   out=%s\n   want=%s (err=%d calls=%d)\n", r.out, want, r.err, g_calls);
    }
    ai_result_t w0 = r;

    /* offset>0 on the SAME url pages the HELD body: no second fetch (g_calls stays
     * 1), and the bytes are gen-1's tail — a re-fetch would be gen 2 and differ. */
    call("HTTPS://example.com/page", 200u, &r);
    expected(body, 250u, 200u, want);
    check(r.err == AI_E_OK && g_calls == 1 && strcmp(r.out, want) == 0,
          "cache: @200 same URL pages held bytes, NO re-fetch (calls still 1)");
    ai_result_t w1 = r;

    /* paging reassembly: strip each window's note, concatenate -> exact 250 bytes. */
    char *n0 = strstr(w0.out, " [bytes "), *n1 = strstr(w1.out, " [bytes ");
    char joined[600] = {0};
    if (n0 && n1) {
        size_t l0 = (size_t)(n0 - w0.out), l1 = (size_t)(n1 - w1.out);
        memcpy(joined, w0.out, l0); memcpy(joined + l0, w1.out, l1); joined[l0 + l1] = 0;
    }
    check(n0 && n1 && strlen(joined) == 250u && memcmp(joined, body, 250u) == 0,
          "paging: two windows reassemble to the exact 250 fetched bytes");
    check(strstr(w0.out, "[bytes 0..200 of 250]") != NULL, "note @0 says more remains");
    check(strstr(w1.out, "[bytes 200..250 of 250]") != NULL, "note @200 says done");

    /* a DIFFERENT url at offset 0 re-fetches (cache is one slot). */
    call("HTTPS://other.test/x", 0u, &r);
    check(r.err == AI_E_OK && g_calls == 2, "different URL @0 triggers a fresh fetch");

    /* fetch failure is fail-closed: AI_E_IO, nothing half-emitted as success. */
    g_fail = 1;
    call("HTTPS://down.test/", 0u, &r);
    check(r.err == AI_E_IO, "TLS/network failure -> AI_E_IO (fail-closed)");

    /* small page: paging note shape over a fully printable body. */
    g_fail = 0; g_calls = 0; g_gen = 0; g_body_len = 5u;
    call("HTTPS://small.test/", 0u, &r);
    check(strstr(r.out, "[bytes 0..5 of 5]") != NULL, "small page paging note correct");

    printf("\n%d checks, %d failed\n", checks, fails);
    if (!fails) { printf("test_ai_web_fetch: ALL PASS\n"); }
    return fails ? 1 : 0;
}
