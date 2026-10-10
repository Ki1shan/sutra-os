/* tests/host/test_tls_x509.c — validate the REAL captured example.com chain.
 *
 * Chain DER files (leaf, intermediate, transit) are produced from the live server
 * by the runner below, then fed to x509_validate exactly as tls.h will. Proves:
 *   1) the real 3-cert chain verifies up to the pinned SSL.com P-384 root,
 *   2) hostname SAN match works (example.com) and a wrong host is rejected,
 *   3) an expired-window "now" is rejected,
 *   4) a one-byte tamper in the leaf TBS breaks the signature (fail-closed).
 * Exit 0 = all pass.  A stub that returns success can't pass 2/3/4.
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "../../user/tls_x509.h"

static int g_fail = 0;
static uint8_t buf[3][4096]; static uint32_t blen[3];

static int load(const char *path, int i) {
    FILE *f = fopen(path, "rb"); if (!f) { printf("  cannot open %s\n", path); return -1; }
    blen[i] = (uint32_t)fread(buf[i], 1, sizeof(buf[i]), f); fclose(f);
    return blen[i] > 0 ? 0 : -1;
}

int main(int argc, char **argv) {
    printf("tls_x509 real example.com chain:\n");
    if (argc < 4) { printf("usage: %s leaf.der int.der transit.der\n", argv[0]); return 2; }
    for (int i = 0; i < 3; i++) if (load(argv[i+1], i)) return 2;

    const uint8_t *certs[3] = { buf[0], buf[1], buf[2] };
    uint32_t lens[3] = { blen[0], blen[1], blen[2] };
    x509_cert leaf;

    int r = x509_validate(certs, lens, 3, "example.com", 20260924120000ULL, &leaf);
    if (r == 0) printf("  ok   valid chain -> pinned root, host+date OK\n");
    else { printf("  FAIL valid chain rejected (r=%d)\n", r); g_fail++; }

    r = x509_validate(certs, lens, 3, "evil.com", 20260924120000ULL, &leaf);
    if (r == -5) printf("  ok   wrong host rejected\n");
    else { printf("  FAIL wrong host got r=%d (want -5)\n", r); g_fail++; }

    r = x509_validate(certs, lens, 3, "example.com", 20200101000000ULL, &leaf);
    if (r == -6) printf("  ok   out-of-window date rejected\n");
    else { printf("  FAIL stale date got r=%d (want -6)\n", r); g_fail++; }

    buf[0][blen[0]/2] ^= 0x01;                       /* corrupt leaf TBS */
    r = x509_validate(certs, lens, 3, "example.com", 20260924120000ULL, &leaf);
    if (r == -3) printf("  ok   tampered leaf rejected (sig fail)\n");
    else { printf("  FAIL tampered leaf got r=%d (want -3)\n", r); g_fail++; }

    printf(g_fail ? "\nRESULT: %d FAILED\n" : "\nRESULT: all x509 checks passed\n", g_fail);
    return g_fail ? 1 : 0;
}
