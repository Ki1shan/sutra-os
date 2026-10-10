/* tests/host/test_tls_crypto.c — RFC test-vector gate for user/tls_crypto.h.
 *
 * Every primitive SUTRA's TLS 1.3 client relies on is checked here against its
 * published vector BEFORE any of it is wired into the guest. Build + run:
 *   gcc -O2 -std=c11 -Wall -Wextra tests/host/test_tls_crypto.c -o /tmp/tcrypto && /tmp/tcrypto
 * Exit 0 = every vector matched; non-zero = a mismatch (nothing is "done because it compiled").
 *
 * Vectors: SHA-256 FIPS 180-4 ("abc"); HMAC RFC 4231 §4.3; HKDF RFC 5869 §A.1;
 * ChaCha20 RFC 8439 §2.4.2; Poly1305 RFC 8439 §2.5.2; AEAD RFC 8439 §2.8.2;
 * X25519 RFC 7748 §5.2.
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "../../user/tls_crypto.h"

static int g_fail = 0;

static uint32_t hx(const char *s, uint8_t *out) {
    uint32_t n = 0;
    for (; s[0] && s[1]; s += 2) {
        int hi = (s[0]<='9')?s[0]-'0':(s[0]|32)-'a'+10;
        int lo = (s[1]<='9')?s[1]-'0':(s[1]|32)-'a'+10;
        out[n++] = (uint8_t)((hi<<4)|lo);
    }
    return n;
}
static void check(const char *name, const uint8_t *got, const char *want_hex) {
    uint8_t want[512]; uint32_t wl = hx(want_hex, want);
    if (memcmp(got, want, wl) == 0) { printf("  ok   %s\n", name); return; }
    printf("  FAIL %s\n       got  ", name);
    for (uint32_t i = 0; i < wl; i++) printf("%02x", got[i]);
    printf("\n       want %s\n", want_hex);
    g_fail++;
}

int main(void) {
    printf("tls_crypto RFC test vectors:\n");

    /* SHA-256 (FIPS 180-4): "abc" */
    { uint8_t d[32]; sha256("abc", 3, d);
      check("SHA-256(\"abc\")", d,
            "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"); }

    /* HMAC-SHA256 (RFC 4231 §4.3): key="Jefe", data="what do ya want for nothing?" */
    { uint8_t d[32];
      hmac_sha256((const uint8_t*)"Jefe", 4,
                  (const uint8_t*)"what do ya want for nothing?", 28, d);
      check("HMAC-SHA256(Jefe)", d,
            "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843"); }

    /* HKDF-SHA256 (RFC 5869 §A.1) */
    { uint8_t ikm[22], salt[13], info[10], prk[32], okm[42];
      hx("0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b", ikm);
      hx("000102030405060708090a0b0c", salt);
      hx("f0f1f2f3f4f5f6f7f8f9", info);
      hkdf_extract(salt, 13, ikm, 22, prk);
      check("HKDF-Extract PRK", prk,
            "077709362c2e32df0ddc3f0dc47bba6390b6c73bb50f9c3122ec844ad7c2b3e5");
      hkdf_expand(prk, info, 10, okm, 42);
      check("HKDF-Expand OKM", okm,
            "3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5bf"
            "34007208d5b887185865"); }

    /* ChaCha20 (RFC 8439 §2.4.2): key=00..1f, counter=1, nonce=00..004a0000_0000 */
    { uint8_t key[32], nonce[12], ct[114];
      const char *pt = "Ladies and Gentlemen of the class of '99: If I could offer "
                       "you only one tip for the future, sunscreen would be it.";
      hx("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f", key);
      hx("000000000000004a00000000", nonce);
      chacha20_xor(key, 1, nonce, (const uint8_t*)pt, ct, 114);
      check("ChaCha20 keystream", ct,
            "6e2e359a2568f98041ba0728dd0d6981e97e7aec1d4360c20a27afccfd9fae0b"
            "f91b65c5524733ab8f593dabcd62b3571639d624e65152ab8f530c359f0861d8"
            "07ca0dbf500d6a6156a38e088a22b65e52bc514d16ccf806818ce91ab7793736"
            "5af90bbf74a35be6b40b8eedf2785e42874d"); }

    /* Poly1305 (RFC 8439 §2.5.2) */
    { uint8_t key[32], mac[16];
      const char *msg = "Cryptographic Forum Research Group";
      hx("85d6be7857556d337f4452fe42d506a80103808afb0db2fd4abff6af4149f51b", key);
      poly1305_mac((const uint8_t*)msg, 34, key, mac);
      check("Poly1305 tag", mac, "a8061dc1305136c6c22b8baf0c0127a9"); }

    /* AEAD_CHACHA20_POLY1305 seal (RFC 8439 §2.8.2) */
    { uint8_t key[32], nonce[12], aad[12], ct[114], tag[16];
      const char *pt = "Ladies and Gentlemen of the class of '99: If I could offer "
                       "you only one tip for the future, sunscreen would be it.";
      hx("808182838485868788898a8b8c8d8e8f909192939495969798999a9b9c9d9e9f", key);
      hx("070000004041424344454647", nonce);
      hx("50515253c0c1c2c3c4c5c6c7", aad);
      aead_seal(key, nonce, aad, 12, (const uint8_t*)pt, 114, ct, tag);
      check("AEAD ciphertext", ct,
            "d31a8d34648e60db7b86afbc53ef7ec2a4aded51296e08fea9e2b5a736ee62d6"
            "3dbea45e8ca9671282fafb69da92728b1a71de0a9e060b2905d6a5b67ecd3b36"
            "92ddbd7f2d778b8c9803aee328091b58fab324e4fad675945585808b4831d7bc"
            "3ff4def08e4b7a9de576d26586cec64b6116");
      check("AEAD tag", tag, "1ae10b594f09e26a7e902ecbd0600691");
      /* round-trip: open must recover plaintext and verify the tag */
      uint8_t rt[114];
      int ok = aead_open(key, nonce, aad, 12, ct, 114, tag, rt);
      if (ok == 0 && memcmp(rt, pt, 114) == 0) printf("  ok   AEAD open round-trip\n");
      else { printf("  FAIL AEAD open round-trip (ok=%d)\n", ok); g_fail++; } }

    /* X25519 (RFC 7748 §5.2) */
    { uint8_t scalar[32], u[32], out[32];
      hx("a546e36bf0527c9d3b16154b82465edd62144c0ac1fc5a18506a2244ba449ac4", scalar);
      hx("e6db6867583030db3594c1a424b15f7c726624ec26b3353b10a903a6d0ab1c4c", u);
      x25519(out, scalar, u);
      check("X25519 scalarmult", out,
            "c3da55379de9c6908e94ea4df28d084f32eccf03491c71f754b4075577a28552"); }

    /* SHA-384 / SHA-512 (FIPS 180-4): "abc" */
    { uint8_t d[48]; sha384("abc", 3, d);
      check("SHA-384(\"abc\")", d,
            "cb00753f45a35e8bb5a03d699ac65007272c32ab0eded1631a8b605a43ff5bed"
            "8086072ba1e7cc2358baeca134c825a7"); }
    { uint8_t d[64]; sha512("abc", 3, d);
      check("SHA-512(\"abc\")", d,
            "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a"
            "2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f"); }
    /* multi-block SHA-384: 112 chars (FIPS 180-4 two-block message) */
    { uint8_t d[48];
      sha384("abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmn"
             "hijklmnoijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu", 112, d);
      check("SHA-384(2-block)", d,
            "09330c33f71147e83d192fc782cd1b4753111b173b3b05d22fa08086e3b0f712"
            "fcc7c71a557e2db966c3e9fa91746039"); }

    /* PLACEHOLDER_MAIN2 */

    printf(g_fail ? "\nRESULT: %d FAILED\n" : "\nRESULT: all vectors passed\n", g_fail);
    return g_fail ? 1 : 0;
}

