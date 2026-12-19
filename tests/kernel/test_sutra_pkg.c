/*
 * tests/kernel/test_sutra_pkg.c — Phase 4.3 host proof: the .SUTRA package
 * format.
 *
 * Parses a REAL package authored by the canonical builder
 * (scripts/make_sutra_pkg.py — the Makefile writes build/pkg_fixture.sutra
 * fresh before running this test) using ONLY the pure logic in
 * user/sutra_pkg.h — no syscalls, no kernel .c linked. The bytes under test
 * are exactly what ships, and the assertions pin the builder and the guest
 * reader to the same layout:
 *
 *   1. header parse: magic, version, lengths, and the 32-byte payload hash
 *      survive the round trip byte for byte;
 *   2. manifest fields: name/version/entry read back exactly as authored, an
 *      unknown key is absent (never guessed), values are trimmed;
 *   3. name validation: safe names pass, path separators and leading dots do
 *      not — this is what keeps a package NAME from ever becoming a path;
 *   4. refusal honesty: bad magic, wrong version, out-of-range lengths, a
 *      truncated buffer, and a corrupted payload byte each fail with the
 *      specific negative the header documents (the corrupted-payload case is
 *      detected the same way the guest installer detects it: hash mismatch).
 */

#include "../../user/sutra_pkg.h"
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include "../../user/tls_crypto.h"
#pragma GCC diagnostic pop
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int tests_run = 0;
static int tests_failed = 0;

#define CHECK(cond, msg) do {                       \
    tests_run++;                                    \
    if (!(cond)) {                                  \
        tests_failed++;                             \
        printf("FAIL: %s\n", msg);                  \
    }                                               \
} while (0)

/* Independent SHA-256 (user/tls_crypto.h) over the payload slice: agreeing
 * with the canonical builder's hashlib digest AND with the guest installer's
 * embedded SHA (user/ai_exec.c bytes_hash) is the three-way pin that makes the
 * hash gate trustworthy. */
static void sha256_of(const uint8_t *p, uint32_t n, uint8_t out[32])
{
    sha256_ctx c;
    sha256_init(&c);
    sha256_update(&c, p, n);
    sha256_final(&c, out);
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        printf("FAIL: usage: test_sutra_pkg <fixture.sutra>\n");
        return 2;
    }
    FILE *f = fopen(argv[1], "rb");
    if (!f) {
        printf("FAIL: cannot open package %s\n", argv[1]);
        return 2;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 52) {
        printf("FAIL: file shorter than a package header\n");
        return 2;
    }
    uint8_t *blob = malloc((size_t)sz);
    if (!blob || fread(blob, 1, (size_t)sz, f) != (size_t)sz) {
        printf("FAIL: cannot read package\n");
        return 2;
    }
    fclose(f);

    /* ---- 1. header parse ---- */
    sutra_pkg_header_t h;
    int rc = sutra_pkg_parse_header(blob, (uint32_t)sz, &h);
    CHECK(rc == 0, "sutra_pkg_parse_header accepts the canonical builder output");
    CHECK(h.version == SUTRA_PKG_VERSION, "header version is 1");
    CHECK(h.manifest_len > 0 && h.manifest_len <= SUTRA_PKG_MANIFEST_MAX,
          "manifest length in range");
    CHECK(h.payload_len > 0 && h.payload_len <= SUTRA_PKG_PAYLOAD_MAX,
          "payload length in range");
    CHECK((uint64_t)sz == (uint64_t)SUTRA_PKG_HEADER_SIZE + h.manifest_len +
                              h.payload_len,
          "file size is exactly header + manifest + payload");
    /* The payload sits where the header says, and its hash — computed here
     * with an INDEPENDENT SHA-256 — equals the header's declared digest. This
     * is the exact gate the guest installer enforces before installing. */
    const uint8_t *payload = blob + SUTRA_PKG_HEADER_SIZE + h.manifest_len;
    uint8_t computed[32];
    sha256_of(payload, h.payload_len, computed);
    CHECK(memcmp(computed, h.payload_sha256, 32) == 0,
          "independent SHA-256 of the payload equals the header digest");

    /* The C header builder must produce the SAME 52 bytes as the canonical
     * python builder — byte-for-byte, hash included. */
    {
        uint8_t built[SUTRA_PKG_HEADER_SIZE];
        sutra_pkg_build_header(built, h.manifest_len, h.payload_len,
                               h.payload_sha256);
        CHECK(memcmp(built, blob, SUTRA_PKG_HEADER_SIZE) == 0,
              "sutra_pkg_build_header reproduces the canonical 52 bytes");
    }

    /* ---- 2. manifest fields ---- */
    const char *man = (const char *)(blob + SUTRA_PKG_HEADER_SIZE);
    char val[128];
    CHECK(sutra_pkg_manifest_field(man, h.manifest_len, "name", val, sizeof val) == 0
              && strcmp(val, "pkgdemo") == 0,
          "manifest name= reads back exactly");
    CHECK(sutra_pkg_manifest_field(man, h.manifest_len, "entry", val, sizeof val) == 0
              && strcmp(val, "PKGDEMO.ELF") == 0,
          "manifest entry= reads back exactly (trimmed)");
    CHECK(sutra_pkg_manifest_field(man, h.manifest_len, "version", val, sizeof val) == 0
              && strcmp(val, "1.0") == 0,
          "manifest version= reads back exactly");
    CHECK(sutra_pkg_manifest_field(man, h.manifest_len, "nonexistent", val,
                                   sizeof val) == -1,
          "an unknown manifest key is absent, never guessed");
    CHECK(sutra_pkg_manifest_field(man, h.manifest_len, "description", val,
                                   sizeof val) == 0 && val[0] != 0,
          "description= present and non-empty");

    /* ---- 3. name validation: a NAME must never become a PATH ---- */
    CHECK(sutra_pkg_name_ok("hello") == 1, "plain name accepted");
    CHECK(sutra_pkg_name_ok("PKG-DEMO.v2") == 1, "dotted/dashed name accepted");
    CHECK(sutra_pkg_name_ok("../evil") == 0, "path traversal rejected");
    CHECK(sutra_pkg_name_ok("a/b") == 0, "slash rejected");
    CHECK(sutra_pkg_name_ok("a\\b") == 0, "backslash rejected");
    CHECK(sutra_pkg_name_ok(".hidden") == 0, "leading-dot rejected");
    CHECK(sutra_pkg_name_ok("") == 0, "empty rejected");
    {
        char long_name[SUTRA_PKG_NAME_MAX + 2];
        memset(long_name, 'a', sizeof(long_name) - 1);
        long_name[sizeof(long_name) - 1] = 0;
        CHECK(sutra_pkg_name_ok(long_name) == 0, "over-long name rejected");
    }

    /* ---- 4. refusals, each with the documented specific negative ---- */
    uint8_t scratch[64];
    memcpy(scratch, blob, 64);
    scratch[0] = 'X';
    CHECK(sutra_pkg_parse_header(scratch, 64, &h) == -1, "bad magic -> -1");

    memcpy(scratch, blob, 64);
    sutra_pkg_put_le32(scratch + 8, 2u);
    CHECK(sutra_pkg_parse_header(scratch, 64, &h) == -3, "future version -> -3");

    memcpy(scratch, blob, 64);
    sutra_pkg_put_le32(scratch + 12, 0u);
    CHECK(sutra_pkg_parse_header(scratch, 64, &h) == -4, "zero manifest length -> -4");

    memcpy(scratch, blob, 64);
    sutra_pkg_put_le32(scratch + 16, SUTRA_PKG_PAYLOAD_MAX + 1u);
    CHECK(sutra_pkg_parse_header(scratch, 64, &h) == -4, "oversized payload -> -4");

    CHECK(sutra_pkg_parse_header(blob, 51, &h) == -2, "truncated buffer -> -2");

    /* Corrupted payload byte: recompute the hash over the corrupted payload
     * with the independent SHA-256 and require it to MISS the header digest —
     * the exact failure the installer must report (AI_E_VERIFY). */
    /* ---- corruption gate (fresh header: the refusal tests above poison `h`
     * with the rejected lengths by design — parse fills, then validates) ---- */
    CHECK(sutra_pkg_parse_header(blob, (uint32_t)sz, &h) == 0,
          "pristine header re-parses after the refusal battery");
    {
        uint8_t *bad = malloc((size_t)sz);
        memcpy(bad, blob, (size_t)sz);
        bad[SUTRA_PKG_HEADER_SIZE + h.manifest_len + 123] ^= 0xFF;
        sutra_pkg_header_t hb;
        CHECK(sutra_pkg_parse_header(bad, (uint32_t)sz, &hb) == 0,
              "corrupted payload still parses (hash check is the gate)");
        uint8_t bad_hash[32];
        sha256_of(bad + SUTRA_PKG_HEADER_SIZE + hb.manifest_len,
                  hb.payload_len, bad_hash);
        CHECK(memcmp(bad_hash, hb.payload_sha256, 32) != 0,
              "corrupted payload FAILS the header hash (the installer's gate)");
        int diffs = 0;
        for (uint32_t i = 0; i < h.payload_len; i++) {
            if (bad[SUTRA_PKG_HEADER_SIZE + hb.manifest_len + i] != payload[i]) {
                diffs++;
            }
        }
        CHECK(diffs == 1, "exactly one payload byte differs after corruption");
        free(bad);
    }

    free(blob);
    printf("%s: %d checks, %d failure(s)\n", "test_sutra_pkg", tests_run,
           tests_failed);
    if (tests_failed == 0) {
        printf("test_sutra_pkg: ALL PASS — .SUTRA layout, manifest fields, name "
               "validation, and refusal semantics all verified against "
               "canonical-builder bytes\n");
        return 0;
    }
    return 1;
}
