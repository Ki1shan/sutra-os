/* tests/host/test_tls_ec.c — verify user/tls_ec.h ECDSA against openssl-made signatures.
 *
 *   gcc -O2 -std=c11 -Wall -Wextra tests/host/test_tls_ec.c -o /tmp/tec && /tmp/tec
 *
 * Vectors were produced by openssl over the message
 *   "The quick brown fox jumps over the lazy dog"
 * for three real-world cases the cert chains use:
 *   1) P-256 / SHA-256        (leaf certs)
 *   2) P-256 key / SHA-384    (256-bit order, 384-bit hash → left-truncation path)
 *   3) P-384 / SHA-384        (P-384 CAs)
 * Each is checked to VERIFY, and a one-byte-corrupted copy is checked to be REJECTED
 * (so a always-return-1 stub can't pass). Exit 0 = all good.
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "../../user/tls_ec.h"

static int g_fail = 0;
static const char *MSG = "The quick brown fox jumps over the lazy dog";

static uint32_t hx(const char *s, uint8_t *out) {
    uint32_t n = 0;
    for (; s[0] && s[1]; s += 2) {
        int hi = (s[0]<='9')?s[0]-'0':(s[0]|32)-'a'+10;
        int lo = (s[1]<='9')?s[1]-'0':(s[1]|32)-'a'+10;
        out[n++] = (uint8_t)((hi<<4)|lo);
    }
    return n;
}

static void run(const char *name, ec_curve *cv, int use384,
                const char *qx_h, const char *qy_h,
                const char *r_h, const char *s_h) {
    uint8_t qx[48], qy[48], r[48], s[48], h[64];
    uint32_t xl = hx(qx_h, qx), yl = hx(qy_h, qy);
    uint32_t rl = hx(r_h, r), sl = hx(s_h, s);
    uint32_t hl;
    if (use384) { sha384(MSG, strlen(MSG), h); hl = 48; }
    else        { sha256(MSG, strlen(MSG), h); hl = 32; }
    (void)xl; (void)yl;

    int ok = ecdsa_verify(cv, qx, qy, h, hl, r, rl, s, sl);
    if (ok == 1) printf("  ok   %s verify\n", name);
    else { printf("  FAIL %s verify (got %d)\n", name, ok); g_fail++; }

    /* corrupt one hash byte -> must be rejected */
    uint8_t hbad[64]; memcpy(hbad, h, hl); hbad[0] ^= 0x01;
    int bad = ecdsa_verify(cv, qx, qy, hbad, hl, r, rl, s, sl);
    if (bad == 0) printf("  ok   %s rejects tampered digest\n", name);
    else { printf("  FAIL %s accepted tampered digest\n", name); g_fail++; }
}

int main(void) {
    printf("tls_ec ECDSA verify vectors (openssl-generated):\n");
    ec_curve p256, p384;
    ec_p256(&p256); ec_p384(&p384);

    run("P-256/SHA-256", &p256, 0,
        "7e52f3a2749f64fd376ef4c03c9f28e22b7952d685714b5053fd4f04b2c96681",
        "d86d70dc7cdd7b4aa56e8747346eeca2e1f8116ea2f5664d3e9f4f5d2d720180",
        "22DBA9A6C4D334C1FEC559679D4459167D36DB778A5B93E6CD1AF096267A2D3C",
        "B62EFB609DA1692134B0F4F462FFF59E1A29EA61E53D7CAFE2CA691A7CDD2F0E");

    run("P-256/SHA-384", &p256, 1,
        "cb188ad80882539ffe884844efcc6e5317edf6333b6f820dfcfe16f6abfff190",
        "9e6372818b1ba39d1e9133710e3d0ef3119d141f1963774947937096f9d53002",
        "F55A16D0E4785FEFE15CB445EC02184A6BA4268896AD092E07952072AA6B296C",
        "D7B74DAE6FE6BEDF9741F810C8919C2A77800BD5A5ECC44A026F81E21B9C7843");

    run("P-384/SHA-384", &p384, 1,
        "27e4dc93d95c0e3b54bf50a9f4930e99844af9c4d2eb3cf4fed24fa13f729cb4"
        "1a83d141d45f1120101e334c42c325df",
        "8fd8cca056fa04f16ed2ec7b90ea6b645f5c72c2d1c5307ca687236737eb5115"
        "a110fd4c6d20787840657e4f5d51c157",
        "614A923CBCC6FEABB95F82A7A8159273A7DA81543127917BBE40F3FD87802A58"
        "3D1EBED1BF7E8693F30FE45F86B965EA",
        "1CD28B48849BE2A0C4DE3AD51BA8B1CFC2B970BBD075BA511936318CC20AF5EC"
        "B2F18774B8CFA5894ABA7012E32B2CDE");

    printf(g_fail ? "\nRESULT: %d FAILED\n" : "\nRESULT: all ECDSA vectors passed\n", g_fail);
    return g_fail ? 1 : 0;
}
