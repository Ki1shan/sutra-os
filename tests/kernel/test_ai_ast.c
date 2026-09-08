/*
 * tests/kernel/test_ai_ast.c
 *
 * v0.8 Phase 7. Host-side proof of the SUTRA AST v1 security boundary — the code
 * that decides whether untrusted model output is allowed to become an OS action
 * (user/ai_ast.c, spec ai/schema/sutra_ast_v1.md).
 *
 *   1. CRC-32 agrees byte-for-byte with Python's zlib.crc32(), which the host
 *      bridge uses to build frames. If these ever disagree, every frame is
 *      rejected, so this is pinned with the standard check vectors.
 *   2. Path semantics: absolute, root-only, 8.3, narrow charset. Directory
 *      traversal and wildcards are UNREPRESENTABLE, not filtered.
 *   3. Round trip: encode -> decode preserves every argument type exactly, and
 *      canonicalises paths to upper case (FAT16 is case-insensitive).
 *   4. Every rejection class in spec §5 fires for the input that should trigger
 *      it, and fires with the RIGHT reason code — a validator that rejects
 *      everything would pass a weaker test, so valid frames must be accepted too.
 *   5. Encode refuses to emit anything decode would reject (no self-own frames).
 *
 * Built with -fsanitize=address,undefined so "the decoder never reads outside
 * the supplied buffer" is machine-checked rather than asserted in a comment.
 *
 * Build/run (Makefile `test` target):
 *   gcc -Wall -Wextra -DHOST_TEST -fsanitize=address,undefined \
 *       -o build/test_ai_ast tests/kernel/test_ai_ast.c user/ai_ast.c
 */

#include <stdio.h>
#include <stdint.h>
#include "../../user/ai_ast.h"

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

#define CHECK_REJ(buf, len, want, msg) do { \
    ai_ast_t a; \
    int r = ai_decode((buf), (len), &a); \
    tests_run++; \
    if (r != (want)) { \
        tests_failed++; \
        printf("FAIL: %s — got %s, want %s (%s:%d)\n", msg, ai_rej_name(r), \
               ai_rej_name(want), __FILE__, __LINE__); \
    } else { \
        printf("PASS: %s (rejected: %s)\n", msg, ai_rej_name(r)); \
    } \
} while (0)

/* ---- raw frame surgery: build inputs ai_encode() would refuse to produce ---- */

static uint8_t fr[AI_FRAME_MAX * 2];
static uint32_t frlen;

static void set16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void set32(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; i++) { p[i] = (uint8_t)(v >> (8 * i)); }
}
static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* Recompute the body CRC after tampering, so a test targets the layer it means
 * to and does not accidentally get an AI_REJ_CRC from every mutation. */
static void refresh_crc(uint8_t *f)
{
    set32(f + 16, ai_crc32(f + AI_HDR_SIZE, get32(f + 12)));
}

/* A canonical, valid model_action: fs.write(path="/AI_OUT.TXT", str="hi"). */
static void build_ok(void)
{
    ai_arg_t args[2];
    ai_arg_set_str(&args[0], AI_T_PATH, "/AI_OUT.TXT");
    ai_arg_set_str(&args[1], AI_T_STR,  "hi");
    frlen = ai_encode(AI_KIND_ACTION, 42u, 7u, args, 2, fr, sizeof(fr));
}

static int path_ok(const char *s)
{
    uint32_t n = 0;
    while (s[n]) { n++; }
    return ai_path_valid(s, n);
}

int main(void)
{
    /* -------- 1. CRC-32 must equal Python zlib.crc32() -------------------- */
    CHECK(ai_crc32((const uint8_t *)"", 0) == 0x00000000u,
          "crc32(\"\") == 0 (zlib)");
    CHECK(ai_crc32((const uint8_t *)"123456789", 9) == 0xCBF43926u,
          "crc32(\"123456789\") == 0xCBF43926 (standard check value)");
    {
        static const uint8_t v[5] = { 0, 1, 2, 3, 255 };
        CHECK(ai_crc32(v, 5) == 0x7B35F858u, "crc32 binary vector matches zlib");
    }

    /* -------- 2. path semantics (spec §4) -------------------------------- */
    CHECK(path_ok("/A"),             "path: shortest legal name");
    CHECK(path_ok("/HELLO.TXT"),     "path: 8.3 upper case");
    CHECK(path_ok("/hello.txt"),     "path: lower case accepted (FAT16 is case-insensitive)");
    CHECK(path_ok("/AI_OUT.TXT"),    "path: underscore allowed");
    CHECK(path_ok("/12345678.ELF"),  "path: full 8.3 width");
    CHECK(!path_ok("/"),             "path: bare root names no file");
    CHECK(!path_ok("A.TXT"),         "path: relative rejected");
    CHECK(!path_ok("/SUB/F.TXT"),    "path: subdirectory rejected (root-only FS)");
    CHECK(!path_ok("/../F.TXT"),     "path: traversal rejected");
    CHECK(!path_ok("/.."),           "path: dot-dot rejected");
    CHECK(!path_ok("/123456789.TXT"),"path: base > 8 rejected");
    CHECK(!path_ok("/F.TOOLONG"),    "path: ext > 3 rejected");
    CHECK(!path_ok("/F."),           "path: trailing dot rejected");
    CHECK(!path_ok("/.TXT"),         "path: empty base rejected");
    CHECK(!path_ok("/A B.TXT"),      "path: space rejected");
    CHECK(!path_ok("/A*.TXT"),       "path: wildcard rejected");
    CHECK(!path_ok("/A.B.C"),        "path: second dot rejected");
    CHECK(!path_ok("/12345678.ELFX"),"path: over AI_PATH_MAX rejected");
    {
        const char ctl[] = { '/', 'A', 0x01, 0 };
        CHECK(!path_ok(ctl), "path: control byte rejected");
    }

    /* -------- 3. round trip: valid frames must be ACCEPTED exactly --------- */
    {
        ai_arg_t args[4];
        ai_arg_set_str(&args[0], AI_T_PATH, "/hello.txt");   /* lower case in  */
        ai_arg_set_str(&args[1], AI_T_STR,  "hi there");
        args[2].type = AI_T_U64;  args[2].len = 8; args[2].u = 0xDEADBEEFCAFEBABEull;
        args[3].type = AI_T_I64;  args[3].len = 8; args[3].i = -12345;
        uint32_t n = ai_encode(AI_KIND_ACTION, 7u, 3u, args, 4, fr, sizeof(fr));
        CHECK(n == AI_HDR_SIZE + 4u + (4u + 10u) + (4u + 8u) + (4u + 8u) + (4u + 8u),
              "encode: frame length is header + body, exactly");

        ai_ast_t a;
        int r = ai_decode(fr, n, &a);
        CHECK(r == AI_REJ_OK,            "decode: valid 4-arg action accepted");
        CHECK(a.kind == AI_KIND_ACTION,  "round trip: kind");
        CHECK(a.seq == 7u,               "round trip: seq");
        CHECK(a.opcode == 3u,            "round trip: opcode");
        CHECK(a.n_args == 4u,            "round trip: n_args");
        CHECK(a.args[0].type == AI_T_PATH, "round trip: arg0 type");
        CHECK(a.args[0].s[1] == 'H' && a.args[0].s[6] == '.' && a.args[0].s[7] == 'T',
              "round trip: path canonicalised to upper case");
        CHECK(a.args[1].s[0] == 'h' && a.args[1].len == 8,
              "round trip: str payload preserved verbatim (not upper-cased)");
        CHECK(a.args[2].u == 0xDEADBEEFCAFEBABEull, "round trip: u64 exact");
        CHECK(a.args[3].i == -12345,                "round trip: i64 sign preserved");
    }
    {
        ai_arg_t b;
        b.type = AI_T_BOOL; b.len = 1; b.u = 1; b.s[0] = 0; b.i = 0;
        uint32_t n = ai_encode(AI_KIND_RESULT, 1u, 0u, &b, 1, fr, sizeof(fr));
        ai_ast_t a;
        CHECK(n > 0 && ai_decode(fr, n, &a) == AI_REJ_OK && a.args[0].u == 1u,
              "round trip: bool true");
    }
    {
        uint32_t n = ai_encode(AI_KIND_CANCEL, 9u, 0u, 0, 0, fr, sizeof(fr));
        ai_ast_t a;
        CHECK(n == AI_HDR_SIZE + 4u, "encode: zero-arg frame is header + 4-byte body");
        CHECK(ai_decode(fr, n, &a) == AI_REJ_OK && a.n_args == 0u,
              "decode: zero-arg cancel accepted");
    }

    /* -------- 4. every rejection class, with the right reason ------------- */
    build_ok();
    CHECK(frlen > 0, "fixture: canonical action frame built");

    CHECK_REJ(fr, AI_HDR_SIZE - 1u, AI_REJ_SHORT, "truncated below header");
    CHECK_REJ(fr, 0u,               AI_REJ_SHORT, "zero-length input");
    {
        ai_ast_t a;
        CHECK(ai_decode(0, 64u, &a) == AI_REJ_SHORT, "NULL buffer refused");
        CHECK(ai_decode(fr, frlen, 0) == AI_REJ_SHORT, "NULL output refused");
    }

    build_ok(); fr[0] = 'X';
    CHECK_REJ(fr, frlen, AI_REJ_MAGIC, "bad magic");

    build_ok(); set16(fr + 4, 2u);
    CHECK_REJ(fr, frlen, AI_REJ_VERSION, "future schema version not best-effort parsed");

    build_ok(); set16(fr + 6, 0u);
    CHECK_REJ(fr, frlen, AI_REJ_KIND, "kind 0");
    build_ok(); set16(fr + 6, 8u);
    CHECK_REJ(fr, frlen, AI_REJ_KIND, "kind above the last defined");

    build_ok(); set32(fr + 12, AI_BODY_MAX + 1u); refresh_crc(fr);
    CHECK_REJ(fr, frlen, AI_REJ_LENGTH, "body_len over AI_BODY_MAX");
    build_ok(); set32(fr + 12, 3u); refresh_crc(fr);
    CHECK_REJ(fr, frlen, AI_REJ_LENGTH, "body_len below the 4-byte minimum");
    build_ok();
    CHECK_REJ(fr, frlen - 1u, AI_REJ_LENGTH, "body_len overruns the supplied buffer");

    build_ok(); fr[AI_HDR_SIZE + 5u] ^= 0xFFu;
    CHECK_REJ(fr, frlen, AI_REJ_CRC, "tampered body fails CRC");

    build_ok(); set16(fr + AI_HDR_SIZE + 2u, (uint16_t)(AI_ARG_MAX + 1u)); refresh_crc(fr);
    CHECK_REJ(fr, frlen, AI_REJ_ARGC, "n_args above AI_ARG_MAX");

    build_ok(); set16(fr + AI_HDR_SIZE + 4u, 99u); refresh_crc(fr);
    CHECK_REJ(fr, frlen, AI_REJ_ARGTYPE, "unknown argument type");

    build_ok(); set16(fr + AI_HDR_SIZE + 6u, 0u); refresh_crc(fr);
    CHECK_REJ(fr, frlen, AI_REJ_ARGLEN, "zero-length path argument");

    build_ok(); set16(fr + AI_HDR_SIZE + 6u, 250u); refresh_crc(fr);
    CHECK_REJ(fr, frlen, AI_REJ_ARGLEN, "argument length overruns the body");

    build_ok(); fr[AI_HDR_SIZE + 8u] = 0x01u; refresh_crc(fr);
    CHECK_REJ(fr, frlen, AI_REJ_NONASCII, "control byte inside a text argument");
    build_ok(); fr[AI_HDR_SIZE + 8u] = 0x7Fu; refresh_crc(fr);
    CHECK_REJ(fr, frlen, AI_REJ_NONASCII, "DEL byte inside a text argument");

    /* Valid ASCII, illegal path: "/AI_OUT.TXT" -> "/AI/OUT.TXT". Only the
     * semantic layer can catch this, which is the point of having one. */
    build_ok(); fr[AI_HDR_SIZE + 11u] = '/'; refresh_crc(fr);
    CHECK_REJ(fr, frlen, AI_REJ_PATH, "printable-ASCII path with a subdirectory separator");

    build_ok(); fr[frlen] = 0u; set32(fr + 12, get32(fr + 12) + 1u); refresh_crc(fr);
    CHECK_REJ(fr, frlen + 1u, AI_REJ_TRAILING, "unconsumed byte after the last argument");

    {   /* fixed-width types must carry exactly their width */
        ai_arg_t u; u.type = AI_T_U64; u.len = 8; u.u = 1; u.i = 0; u.s[0] = 0;
        frlen = ai_encode(AI_KIND_ACTION, 1u, 1u, &u, 1, fr, sizeof(fr));
        set16(fr + AI_HDR_SIZE + 6u, 4u); set32(fr + 12, get32(fr + 12) - 4u);
        refresh_crc(fr);
        CHECK_REJ(fr, frlen - 4u, AI_REJ_ARGLEN, "u64 argument with a 4-byte payload");
    }
    {   /* bool is 0 or 1 — not "any nonzero" */
        ai_arg_t b; b.type = AI_T_BOOL; b.len = 1; b.u = 1; b.i = 0; b.s[0] = 0;
        frlen = ai_encode(AI_KIND_RESULT, 1u, 0u, &b, 1, fr, sizeof(fr));
        fr[AI_HDR_SIZE + 8u] = 2u; refresh_crc(fr);
        CHECK_REJ(fr, frlen, AI_REJ_ARGTYPE, "bool payload other than 0 or 1");
    }

    /* -------- 5. encode never emits what decode would reject -------------- */
    {
        ai_arg_t a;
        ai_arg_set_str(&a, AI_T_PATH, "/OK.TXT");
        CHECK(ai_encode(0u, 1u, 1u, &a, 1, fr, sizeof(fr)) == 0,
              "encode refuses an undefined kind");
        CHECK(ai_encode(AI_KIND_ACTION, 1u, 1u, &a, (uint16_t)(AI_ARG_MAX + 1u),
                        fr, sizeof(fr)) == 0,
              "encode refuses more than AI_ARG_MAX arguments");
        CHECK(ai_encode(AI_KIND_ACTION, 1u, 1u, &a, 1, fr, AI_HDR_SIZE) == 0,
              "encode refuses to overrun the output buffer");
        CHECK(ai_encode(AI_KIND_ACTION, 1u, 1u, 0, 1, fr, sizeof(fr)) == 0,
              "encode refuses n_args > 0 with a NULL argument array");

        ai_arg_set_str(&a, AI_T_PATH, "/SUB/F.TXT");
        CHECK(ai_encode(AI_KIND_ACTION, 1u, 1u, &a, 1, fr, sizeof(fr)) == 0,
              "encode refuses an illegal path argument");
        ai_arg_set_str(&a, AI_T_STR, "x");
        a.s[0] = 0x07; /* BEL */
        CHECK(ai_encode(AI_KIND_ACTION, 1u, 1u, &a, 1, fr, sizeof(fr)) == 0,
              "encode refuses a non-printable text argument");
        a.type = AI_T_BOOL; a.len = 1; a.u = 7;
        CHECK(ai_encode(AI_KIND_ACTION, 1u, 1u, &a, 1, fr, sizeof(fr)) == 0,
              "encode refuses an out-of-range bool");
        a.type = 77u;
        CHECK(ai_encode(AI_KIND_ACTION, 1u, 1u, &a, 1, fr, sizeof(fr)) == 0,
              "encode refuses an unknown argument type");
        a.type = AI_T_STR; a.len = 0; a.s[0] = 0;
        CHECK(ai_encode(AI_KIND_ACTION, 1u, 1u, &a, 1, fr, sizeof(fr)) == 0,
              "encode refuses an empty text argument");
    }

    printf("\n%d checks, %d failed\n", tests_run, tests_failed);
    if (tests_failed == 0) {
        printf("test_ai_ast: ALL PASS\n");
        return 0;
    }
    return 1;
}

