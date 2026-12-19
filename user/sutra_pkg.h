#ifndef SUTRA_PKG_H
#define SUTRA_PKG_H

/*
 * user/sutra_pkg.h — the .SUTRA local package container, pure logic only.
 *
 * A .SUTRA package is ONE file (so mtools can drop it anywhere and the FAT16
 * driver needs no new features):
 *
 *   offset  size  field
 *   0       8     magic "SUTAPKG"
 *   8       4     format version, LE32, currently 1
 *   12      4     manifest length M, LE32 (1..SUTRA_PKG_MANIFEST_MAX)
 *   16      4     payload length P, LE32 (1..SUTRA_PKG_PAYLOAD_MAX)
 *   20      32    SHA-256 of the payload (what /APPS/<entry> must hash to)
 *   52      M     manifest: UTF-8 text, one "key: value" per line
 *   52+M    P     payload: the raw ELF bytes to install
 *
 * The manifest keys this OS reads: name, version, entry, description. Anything
 * else is carried but ignored — the parser never guesses.
 *
 * Everything here is PURE: no syscalls, no allocation, freestanding C — so the
 * host test (tests/kernel/test_sutra_pkg.c) runs it under ASan against bytes
 * the canonical builder (scripts/make_sutra_pkg.py) authored, exactly like the
 * FAT16 fixture tests. The QEMU side (user/ai_exec.c pkg handlers) streams the
 * same layout through real file syscalls and verifies the hash with the same
 * SHA-256 the fs tools already use.
 *
 * Trust note (R5/R12): a package's manifest is untrusted DATA authored by
 * whoever produced the file. The hash binds the payload to the manifest's
 * declared content, and nothing in this format is ever executed or followed —
 * only the entry NAME is used, and it is validated below before it can touch
 * a path.
 */

#include <stdint.h>

#define SUTRA_PKG_MAGIC0 'S'
/* "SUTAPKG" as bytes; checked byte-wise so no endianness or string-literal
 * alignment assumptions. */
#define SUTRA_PKG_VERSION      1u
#define SUTRA_PKG_HEADER_SIZE  52u
#define SUTRA_PKG_MANIFEST_MAX 2048u
/* 1 MiB payload ceiling for THIS installer path. Real app ELFs in this tree
 * are ~9 KB; the ceiling exists so a handler can refuse honestly
 * (AI_E_UNSUPPORTED) instead of buffering without bound. */
#define SUTRA_PKG_PAYLOAD_MAX  (1024u * 1024u)
/* Longest installable entry name (bytes, excluding NUL): /APPS names may be
 * long VFAT names, but 64 covers every real app and keeps handler buffers
 * fixed-size. */
#define SUTRA_PKG_NAME_MAX     64u

typedef struct sutra_pkg_header {
    uint32_t version;
    uint32_t manifest_len;
    uint32_t payload_len;
    uint8_t  payload_sha256[32];
} sutra_pkg_header_t;

static uint32_t sutra_pkg_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void sutra_pkg_put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

/* Parse the 52-byte header out of the first bytes of a package. `*h` is only
 * written on SUCCESS (a failed parse leaves it untouched, so a caller can
 * keep using the previous state safely). Returns 0, or:
 *   -1 magic mismatch          -2 fewer than 52 bytes available / bad args
 *   -3 unsupported version     -4 manifest/payload length out of range
 * `cap` is how many bytes the caller actually holds (>= 52 to try). */
static int sutra_pkg_parse_header(const uint8_t *buf, uint32_t cap,
                                  sutra_pkg_header_t *h)
{
    static const char magic[8] = { 'S', 'U', 'T', 'A', 'P', 'K', 'G', 0 };
    sutra_pkg_header_t t;
    if (cap < SUTRA_PKG_HEADER_SIZE || !buf || !h) {
        return -2;
    }
    for (uint32_t i = 0; i < 8u; i++) {
        if (buf[i] != (uint8_t)magic[i]) {
            return -1;
        }
    }
    t.version      = sutra_pkg_le32(buf + 8);
    t.manifest_len = sutra_pkg_le32(buf + 12);
    t.payload_len  = sutra_pkg_le32(buf + 16);
    for (uint32_t i = 0; i < 32u; i++) {
        t.payload_sha256[i] = buf[20 + i];
    }
    if (t.version != SUTRA_PKG_VERSION) {
        return -3;
    }
    if (t.manifest_len == 0u || t.manifest_len > SUTRA_PKG_MANIFEST_MAX ||
        t.payload_len == 0u || t.payload_len > SUTRA_PKG_PAYLOAD_MAX) {
        return -4;
    }
    *h = t;
    return 0;
}

/* Author the 52-byte header (host builder and self-checks use this too). */
static void sutra_pkg_build_header(uint8_t *out, uint32_t manifest_len,
                                   uint32_t payload_len,
                                   const uint8_t payload_sha256[32])
{
    static const char magic[8] = { 'S', 'U', 'T', 'A', 'P', 'K', 'G', 0 };
    for (uint32_t i = 0; i < 8u; i++) {
        out[i] = (uint8_t)magic[i];
    }
    sutra_pkg_put_le32(out + 8, SUTRA_PKG_VERSION);
    sutra_pkg_put_le32(out + 12, manifest_len);
    sutra_pkg_put_le32(out + 16, payload_len);
    for (uint32_t i = 0; i < 32u; i++) {
        out[20 + i] = payload_sha256[i];
    }
}

/* Case-sensitive exact-key lookup of one "key: value" line in the manifest.
 * Value is trimmed of leading/trailing spaces/tabs and NUL-terminated.
 * Returns 0 and fills `out` (value may be empty), or -1 if the key is absent,
 * or -2 if the value did not fit (out holds what fit, still NUL-terminated). */
static int sutra_pkg_manifest_field(const char *m, uint32_t mlen,
                                    const char *key, char *out,
                                    uint32_t cap)
{
    if (!m || !key || !out || cap == 0u) {
        return -2;
    }
    uint32_t klen = 0u;
    while (key[klen]) {
        klen++;
    }
    if (klen == 0u) {
        return -1;
    }
    uint32_t at = 0u;
    while (at < mlen) {
        /* one line [at, eol) */
        uint32_t eol = at;
        while (eol < mlen && m[eol] != '\n') {
            eol++;
        }
        if (eol - at > klen && m[at + klen] == ':' &&
            (klen == 0u || m[at + klen - 1u] != ' ')) {
            uint32_t i = 0u;
            while (i < klen && m[at + i] == key[i]) {
                i++;
            }
            if (i == klen) {
                uint32_t v = at + klen + 1u;   /* past ':' */
                while (v < eol && (m[v] == ' ' || m[v] == '\t')) {
                    v++;
                }
                uint32_t end = eol;
                while (end > v && (m[end - 1u] == ' ' || m[end - 1u] == '\t' ||
                                   m[end - 1u] == '\r')) {
                    end--;
                }
                uint32_t n = end - v;
                if (n >= cap) {
                    for (uint32_t j = 0; j < cap - 1u; j++) {
                        out[j] = m[v + j];
                    }
                    out[cap - 1u] = 0;
                    return -2;
                }
                for (uint32_t j = 0; j < n; j++) {
                    out[j] = m[v + j];
                }
                out[n] = 0;
                return 0;
            }
        }
        at = eol + 1u;
    }
    return -1;
}

/* A package/entry NAME is a single path component: 1..64 bytes of
 * [A-Za-z0-9._-], no separators, no leading dot. Returns 1 if acceptable. */
static int sutra_pkg_name_ok(const char *s)
{
    if (!s || s[0] == 0 || s[0] == '.') {
        return 0;
    }
    for (uint32_t i = 0; s[i]; i++) {
        if (i >= SUTRA_PKG_NAME_MAX) {
            return 0;
        }
        char c = s[i];
        int ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                 (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
        /* '.' allowed, but never a path separator can sneak in because '/' and
         * '\\' are not in the accepted set. */
        if (!ok) {
            return 0;
        }
    }
    return 1;
}

#endif /* SUTRA_PKG_H */
