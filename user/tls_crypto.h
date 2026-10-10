/* user/tls_crypto.h — freestanding crypto primitives for SUTRA's TLS 1.3 client.
 *
 * Pure integer C (no SSE, no libc, no allocation): compiles both into INIT.ELF
 * (USER_CFLAGS: -ffreestanding -mno-sse -msoft-float) and on the host with gcc
 * for the RFC-test-vector gate (tests/host/test_tls_crypto.c). Every primitive
 * here is standardized and checked against its published vectors — nothing about
 * the values is invented.
 *
 *   SHA-256      FIPS 180-4
 *   HMAC-SHA256  RFC 2104
 *   HKDF         RFC 5869  (+ TLS 1.3 Expand-Label / Derive-Secret, RFC 8446)
 *   ChaCha20     RFC 8439
 *   Poly1305     RFC 8439
 *   AEAD CC-P    RFC 8439  (chacha20-poly1305)
 *   X25519       RFC 7748  (Curve25519 ECDH)
 */
#ifndef SUTRA_TLS_CRYPTO_H
#define SUTRA_TLS_CRYPTO_H
#include <stdint.h>

/* ================= SHA-256 (FIPS 180-4) ================= */
typedef struct { uint32_t h[8]; uint64_t bits; uint8_t buf[64]; uint32_t n; } sha256_ctx;

static const uint32_t SHA256_K[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
};
static inline uint32_t sha_ror(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

static void sha256_init(sha256_ctx *c) {
    c->h[0]=0x6a09e667; c->h[1]=0xbb67ae85; c->h[2]=0x3c6ef372; c->h[3]=0xa54ff53a;
    c->h[4]=0x510e527f; c->h[5]=0x9b05688c; c->h[6]=0x1f83d9ab; c->h[7]=0x5be0cd19;
    c->bits = 0; c->n = 0;
}
static void sha256_block(sha256_ctx *c, const uint8_t *p) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = ((uint32_t)p[i*4]<<24)|((uint32_t)p[i*4+1]<<16)|((uint32_t)p[i*4+2]<<8)|p[i*4+3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = sha_ror(w[i-15],7) ^ sha_ror(w[i-15],18) ^ (w[i-15]>>3);
        uint32_t s1 = sha_ror(w[i-2],17) ^ sha_ror(w[i-2],19) ^ (w[i-2]>>10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    uint32_t a=c->h[0],b=c->h[1],cc=c->h[2],d=c->h[3],e=c->h[4],f=c->h[5],g=c->h[6],h=c->h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = sha_ror(e,6) ^ sha_ror(e,11) ^ sha_ror(e,25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = h + S1 + ch + SHA256_K[i] + w[i];
        uint32_t S0 = sha_ror(a,2) ^ sha_ror(a,13) ^ sha_ror(a,22);
        uint32_t maj = (a & b) ^ (a & cc) ^ (b & cc);
        uint32_t t2 = S0 + maj;
        h=g; g=f; f=e; e=d+t1; d=cc; cc=b; b=a; a=t1+t2;
    }
    c->h[0]+=a; c->h[1]+=b; c->h[2]+=cc; c->h[3]+=d;
    c->h[4]+=e; c->h[5]+=f; c->h[6]+=g; c->h[7]+=h;
}
static void sha256_update(sha256_ctx *c, const void *data, uint32_t len) {
    const uint8_t *p = (const uint8_t *)data;
    c->bits += (uint64_t)len * 8;
    while (len) {
        uint32_t take = 64 - c->n; if (take > len) take = len;
        for (uint32_t i = 0; i < take; i++) c->buf[c->n+i] = p[i];
        c->n += take; p += take; len -= take;
        if (c->n == 64) { sha256_block(c, c->buf); c->n = 0; }
    }
}
static void sha256_final(sha256_ctx *c, uint8_t out[32]) {
    uint64_t bits = c->bits;
    uint8_t pad = 0x80; sha256_update(c, &pad, 1);
    uint8_t z = 0; while (c->n != 56) sha256_update(c, &z, 1);
    uint8_t lb[8]; for (int i = 0; i < 8; i++) lb[i] = (uint8_t)(bits >> (56 - i*8));
    sha256_update(c, lb, 8);
    for (int i = 0; i < 8; i++) {
        out[i*4]=(uint8_t)(c->h[i]>>24); out[i*4+1]=(uint8_t)(c->h[i]>>16);
        out[i*4+2]=(uint8_t)(c->h[i]>>8); out[i*4+3]=(uint8_t)c->h[i];
    }
}
static void sha256(const void *data, uint32_t len, uint8_t out[32]) {
    sha256_ctx c; sha256_init(&c); sha256_update(&c, data, len); sha256_final(&c, out);
}

/* ================= SHA-512 / SHA-384 (FIPS 180-4) ================= */
/* Needed for ECDSA cert signatures over P-384 chains (ecdsa-with-SHA384). */
typedef struct { uint64_t h[8]; uint64_t bits_hi, bits_lo; uint8_t buf[128]; uint32_t n; } sha512_ctx;
static const uint64_t SHA512_K[80] = {
    0x428a2f98d728ae22ULL,0x7137449123ef65cdULL,0xb5c0fbcfec4d3b2fULL,0xe9b5dba58189dbbcULL,
    0x3956c25bf348b538ULL,0x59f111f1b605d019ULL,0x923f82a4af194f9bULL,0xab1c5ed5da6d8118ULL,
    0xd807aa98a3030242ULL,0x12835b0145706fbeULL,0x243185be4ee4b28cULL,0x550c7dc3d5ffb4e2ULL,
    0x72be5d74f27b896fULL,0x80deb1fe3b1696b1ULL,0x9bdc06a725c71235ULL,0xc19bf174cf692694ULL,
    0xe49b69c19ef14ad2ULL,0xefbe4786384f25e3ULL,0x0fc19dc68b8cd5b5ULL,0x240ca1cc77ac9c65ULL,
    0x2de92c6f592b0275ULL,0x4a7484aa6ea6e483ULL,0x5cb0a9dcbd41fbd4ULL,0x76f988da831153b5ULL,
    0x983e5152ee66dfabULL,0xa831c66d2db43210ULL,0xb00327c898fb213fULL,0xbf597fc7beef0ee4ULL,
    0xc6e00bf33da88fc2ULL,0xd5a79147930aa725ULL,0x06ca6351e003826fULL,0x142929670a0e6e70ULL,
    0x27b70a8546d22ffcULL,0x2e1b21385c26c926ULL,0x4d2c6dfc5ac42aedULL,0x53380d139d95b3dfULL,
    0x650a73548baf63deULL,0x766a0abb3c77b2a8ULL,0x81c2c92e47edaee6ULL,0x92722c851482353bULL,
    0xa2bfe8a14cf10364ULL,0xa81a664bbc423001ULL,0xc24b8b70d0f89791ULL,0xc76c51a30654be30ULL,
    0xd192e819d6ef5218ULL,0xd69906245565a910ULL,0xf40e35855771202aULL,0x106aa07032bbd1b8ULL,
    0x19a4c116b8d2d0c8ULL,0x1e376c085141ab53ULL,0x2748774cdf8eeb99ULL,0x34b0bcb5e19b48a8ULL,
    0x391c0cb3c5c95a63ULL,0x4ed8aa4ae3418acbULL,0x5b9cca4f7763e373ULL,0x682e6ff3d6b2b8a3ULL,
    0x748f82ee5defb2fcULL,0x78a5636f43172f60ULL,0x84c87814a1f0ab72ULL,0x8cc702081a6439ecULL,
    0x90befffa23631e28ULL,0xa4506cebde82bde9ULL,0xbef9a3f7b2c67915ULL,0xc67178f2e372532bULL,
    0xca273eceea26619cULL,0xd186b8c721c0c207ULL,0xeada7dd6cde0eb1eULL,0xf57d4f7fee6ed178ULL,
    0x06f067aa72176fbaULL,0x0a637dc5a2c898a6ULL,0x113f9804bef90daeULL,0x1b710b35131c471bULL,
    0x28db77f523047d84ULL,0x32caab7b40c72493ULL,0x3c9ebe0a15c9bebcULL,0x431d67c49c100d4cULL,
    0x4cc5d4becb3e42b6ULL,0x597f299cfc657e2aULL,0x5fcb6fab3ad6faecULL,0x6c44198c4a475817ULL
};
static inline uint64_t sha_ror64(uint64_t x, int n) { return (x >> n) | (x << (64 - n)); }
static void sha512_init_iv(sha512_ctx *c, int is384) {
    if (is384) { c->h[0]=0xcbbb9d5dc1059ed8ULL; c->h[1]=0x629a292a367cd507ULL; c->h[2]=0x9159015a3070dd17ULL;
        c->h[3]=0x152fecd8f70e5939ULL; c->h[4]=0x67332667ffc00b31ULL; c->h[5]=0x8eb44a8768581511ULL;
        c->h[6]=0xdb0c2e0d64f98fa7ULL; c->h[7]=0x47b5481dbefa4fa4ULL; }
    else { c->h[0]=0x6a09e667f3bcc908ULL; c->h[1]=0xbb67ae8584caa73bULL; c->h[2]=0x3c6ef372fe94f82bULL;
        c->h[3]=0xa54ff53a5f1d36f1ULL; c->h[4]=0x510e527fade682d1ULL; c->h[5]=0x9b05688c2b3e6c1fULL;
        c->h[6]=0x1f83d9abfb41bd6bULL; c->h[7]=0x5be0cd19137e2179ULL; }
    c->bits_hi=c->bits_lo=0; c->n=0;
}
static void sha512_block(sha512_ctx *c, const uint8_t *p) {
    uint64_t w[80];
    for (int i = 0; i < 16; i++) { uint64_t v=0; for (int j=0;j<8;j++) v=(v<<8)|p[i*8+j]; w[i]=v; }
    for (int i = 16; i < 80; i++) {
        uint64_t s0 = sha_ror64(w[i-15],1) ^ sha_ror64(w[i-15],8) ^ (w[i-15]>>7);
        uint64_t s1 = sha_ror64(w[i-2],19) ^ sha_ror64(w[i-2],61) ^ (w[i-2]>>6);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    uint64_t a=c->h[0],b=c->h[1],cc=c->h[2],d=c->h[3],e=c->h[4],f=c->h[5],g=c->h[6],h=c->h[7];
    for (int i = 0; i < 80; i++) {
        uint64_t S1 = sha_ror64(e,14) ^ sha_ror64(e,18) ^ sha_ror64(e,41);
        uint64_t ch = (e & f) ^ (~e & g);
        uint64_t t1 = h + S1 + ch + SHA512_K[i] + w[i];
        uint64_t S0 = sha_ror64(a,28) ^ sha_ror64(a,34) ^ sha_ror64(a,39);
        uint64_t maj = (a & b) ^ (a & cc) ^ (b & cc);
        uint64_t t2 = S0 + maj;
        h=g; g=f; f=e; e=d+t1; d=cc; cc=b; b=a; a=t1+t2;
    }
    c->h[0]+=a; c->h[1]+=b; c->h[2]+=cc; c->h[3]+=d; c->h[4]+=e; c->h[5]+=f; c->h[6]+=g; c->h[7]+=h;
}
static void sha512_update(sha512_ctx *c, const void *data, uint32_t len) {
    const uint8_t *p = (const uint8_t*)data;
    uint64_t add = (uint64_t)len * 8; if ((c->bits_lo += add) < add) c->bits_hi++;
    while (len) {
        uint32_t take = 128 - c->n; if (take > len) take = len;
        for (uint32_t i = 0; i < take; i++) c->buf[c->n+i] = p[i];
        c->n += take; p += take; len -= take;
        if (c->n == 128) { sha512_block(c, c->buf); c->n = 0; }
    }
}
static void sha512_final_n(sha512_ctx *c, uint8_t *out, int outlen) {
    uint64_t hi=c->bits_hi, lo=c->bits_lo;
    uint8_t pad = 0x80; sha512_update(c, &pad, 1);
    uint8_t z = 0; while (c->n != 112) sha512_update(c, &z, 1);
    uint8_t lb[16]; for (int i=0;i<8;i++) lb[i]=(uint8_t)(hi>>(56-i*8));
    for (int i=0;i<8;i++) lb[8+i]=(uint8_t)(lo>>(56-i*8));
    sha512_update(c, lb, 16);
    for (int i = 0; i < 8 && i*8 < outlen; i++)
        for (int j = 0; j < 8 && i*8+j < outlen; j++) out[i*8+j]=(uint8_t)(c->h[i]>>(56-j*8));
}
static void sha384(const void *data, uint32_t len, uint8_t out[48]) {
    sha512_ctx c; sha512_init_iv(&c, 1); sha512_update(&c, data, len); sha512_final_n(&c, out, 48);
}
static void sha512(const void *data, uint32_t len, uint8_t out[64]) {
    sha512_ctx c; sha512_init_iv(&c, 0); sha512_update(&c, data, len); sha512_final_n(&c, out, 64);
}

/* ================= HMAC-SHA256 (RFC 2104) ================= */
#define SHA256_LEN 32
typedef struct { sha256_ctx inner; uint8_t okey[64]; } hmac_ctx;
static void hmac_init(hmac_ctx *h, const uint8_t *key, uint32_t klen) {
    uint8_t k[64];
    if (klen > 64) { sha256(key, klen, k); for (int i = 32; i < 64; i++) k[i] = 0; }
    else { uint32_t i = 0; for (; i < klen; i++) k[i] = key[i]; for (; i < 64; i++) k[i] = 0; }
    uint8_t ipad[64];
    for (int i = 0; i < 64; i++) { ipad[i] = k[i] ^ 0x36; h->okey[i] = k[i] ^ 0x5c; }
    sha256_init(&h->inner); sha256_update(&h->inner, ipad, 64);
}
static void hmac_update(hmac_ctx *h, const void *m, uint32_t l) { sha256_update(&h->inner, m, l); }
static void hmac_final(hmac_ctx *h, uint8_t out[32]) {
    uint8_t ih[32]; sha256_final(&h->inner, ih);
    sha256_ctx o; sha256_init(&o); sha256_update(&o, h->okey, 64);
    sha256_update(&o, ih, 32); sha256_final(&o, out);
}
static void hmac_sha256(const uint8_t *key, uint32_t klen, const uint8_t *msg, uint32_t mlen, uint8_t out[32]) {
    hmac_ctx h; hmac_init(&h, key, klen); hmac_update(&h, msg, mlen); hmac_final(&h, out);
}

/* ================= HKDF (RFC 5869) ================= */
static void hkdf_extract(const uint8_t *salt, uint32_t slen, const uint8_t *ikm, uint32_t ilen, uint8_t prk[32]) {
    hmac_sha256(salt, slen, ikm, ilen, prk);
}
static void hkdf_expand(const uint8_t prk[32], const uint8_t *info, uint32_t ilen, uint8_t *okm, uint32_t olen) {
    uint8_t t[32]; uint32_t tlen = 0, done = 0; uint8_t ctr = 1;
    while (done < olen) {
        hmac_ctx h; hmac_init(&h, prk, 32);
        if (tlen) hmac_update(&h, t, tlen);
        hmac_update(&h, info, ilen); hmac_update(&h, &ctr, 1);
        hmac_final(&h, t); tlen = 32;
        uint32_t take = olen - done; if (take > 32) take = 32;
        for (uint32_t i = 0; i < take; i++) okm[done+i] = t[i];
        done += take; ctr++;
    }
}

/* ===== TLS 1.3 HKDF-Expand-Label / Derive-Secret (RFC 8446 §7.1) ===== */
/* struct { uint16 length; opaque label<7..255>; opaque context<0..255>; }
 * where the wire label is "tls13 " concatenated with the caller's label. */
static void tls13_expand_label(const uint8_t secret[32], const char *label,
                               const uint8_t *ctx, uint32_t clen,
                               uint8_t *out, uint16_t olen) {
    uint8_t info[256]; uint32_t p = 0;
    info[p++] = (uint8_t)(olen >> 8); info[p++] = (uint8_t)olen;
    uint32_t ll = 6; for (const char *s = label; *s; s++) ll++;
    info[p++] = (uint8_t)ll;
    const char *pre = "tls13 ";
    for (const char *s = pre; *s; s++) info[p++] = (uint8_t)*s;
    for (const char *s = label; *s; s++) info[p++] = (uint8_t)*s;
    info[p++] = (uint8_t)clen;
    for (uint32_t i = 0; i < clen; i++) info[p++] = ctx[i];
    hkdf_expand(secret, info, p, out, olen);
}
/* Derive-Secret(Secret, Label, Msgs) = Expand-Label(Secret, Label, Hash(Msgs), 32) */
static void tls13_derive_secret(const uint8_t secret[32], const char *label,
                                const uint8_t *msgs, uint32_t mlen, uint8_t out[32]) {
    uint8_t th[32]; sha256(msgs, mlen, th);
    tls13_expand_label(secret, label, th, 32, out, 32);
}

/* ================= ChaCha20 (RFC 8439 §2.3) ================= */
static inline uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1]<<8) | ((uint32_t)p[2]<<16) | ((uint32_t)p[3]<<24);
}
static inline uint32_t rotl32(uint32_t x, int n) { return (x << n) | (x >> (32 - n)); }
#define CHACHA_QR(a,b,c,d) \
    a+=b; d^=a; d=rotl32(d,16); c+=d; b^=c; b=rotl32(b,12); \
    a+=b; d^=a; d=rotl32(d,8);  c+=d; b^=c; b=rotl32(b,7);

static void chacha20_block(const uint8_t key[32], uint32_t counter, const uint8_t nonce[12], uint8_t out[64]) {
    uint32_t s[16];
    s[0]=0x61707865; s[1]=0x3320646e; s[2]=0x79622d32; s[3]=0x6b206574;
    for (int i = 0; i < 8; i++) s[4+i] = le32(key + 4*i);
    s[12] = counter;
    for (int i = 0; i < 3; i++) s[13+i] = le32(nonce + 4*i);
    uint32_t x[16]; for (int i = 0; i < 16; i++) x[i] = s[i];
    for (int i = 0; i < 10; i++) {
        CHACHA_QR(x[0],x[4],x[8], x[12]) CHACHA_QR(x[1],x[5],x[9], x[13])
        CHACHA_QR(x[2],x[6],x[10],x[14]) CHACHA_QR(x[3],x[7],x[11],x[15])
        CHACHA_QR(x[0],x[5],x[10],x[15]) CHACHA_QR(x[1],x[6],x[11],x[12])
        CHACHA_QR(x[2],x[7],x[8], x[13]) CHACHA_QR(x[3],x[4],x[9], x[14])
    }
    for (int i = 0; i < 16; i++) {
        uint32_t v = x[i] + s[i];
        out[4*i]=(uint8_t)v; out[4*i+1]=(uint8_t)(v>>8); out[4*i+2]=(uint8_t)(v>>16); out[4*i+3]=(uint8_t)(v>>24);
    }
}
static void chacha20_xor(const uint8_t key[32], uint32_t counter, const uint8_t nonce[12],
                         const uint8_t *in, uint8_t *out, uint32_t len) {
    uint8_t ks[64]; uint32_t off = 0;
    while (off < len) {
        chacha20_block(key, counter, nonce, ks);
        uint32_t take = len - off; if (take > 64) take = 64;
        for (uint32_t i = 0; i < take; i++) out[off+i] = in[off+i] ^ ks[i];
        off += take; counter++;
    }
}

/* ================= Poly1305 (RFC 8439 §2.5, donna64 radix-2^44) ================= */
typedef unsigned __int128 poly_u128;
static inline uint64_t le64(const uint8_t *p) {
    uint64_t r = 0; for (int i = 0; i < 8; i++) r |= (uint64_t)p[i] << (8*i); return r;
}
static inline void store64(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8*i));
}
typedef struct {
    uint64_t r[3], h[3], pad[2];
    uint32_t leftover; uint8_t buffer[16]; uint8_t final;
} poly1305_state;

static void poly1305_init(poly1305_state *st, const uint8_t key[32]) {
    uint64_t t0 = le64(key+0), t1 = le64(key+8);
    st->r[0] = ( t0                    ) & 0xffc0fffffff;
    st->r[1] = ((t0 >> 44) | (t1 << 20)) & 0xfffffc0ffff;
    st->r[2] = ((t1 >> 24)             ) & 0x00ffffffc0f;
    st->h[0]=st->h[1]=st->h[2]=0;
    st->pad[0]=le64(key+16); st->pad[1]=le64(key+24);
    st->leftover=0; st->final=0;
}
static void poly1305_blocks(poly1305_state *st, const uint8_t *m, uint32_t bytes) {
    const uint64_t hibit = st->final ? 0 : ((uint64_t)1 << 40);
    uint64_t r0=st->r[0], r1=st->r[1], r2=st->r[2];
    uint64_t h0=st->h[0], h1=st->h[1], h2=st->h[2];
    uint64_t s1=r1*(5<<2), s2=r2*(5<<2);
    while (bytes >= 16) {
        uint64_t t0=le64(m+0), t1=le64(m+8);
        h0 += t0 & 0xfffffffffff;
        h1 += ((t0>>44)|(t1<<20)) & 0xfffffffffff;
        h2 += (((t1>>24)) & 0x3ffffffffff) | hibit;
        poly_u128 d0 = (poly_u128)h0*r0 + (poly_u128)h1*s2 + (poly_u128)h2*s1;
        poly_u128 d1 = (poly_u128)h0*r1 + (poly_u128)h1*r0 + (poly_u128)h2*s2;
        poly_u128 d2 = (poly_u128)h0*r2 + (poly_u128)h1*r1 + (poly_u128)h2*r0;
        uint64_t c = (uint64_t)(d0>>44); h0=(uint64_t)d0 & 0xfffffffffff;
        d1 += c; c=(uint64_t)(d1>>44); h1=(uint64_t)d1 & 0xfffffffffff;
        d2 += c; c=(uint64_t)(d2>>42); h2=(uint64_t)d2 & 0x3ffffffffff;
        h0 += c*5; c=h0>>44; h0 &= 0xfffffffffff;
        h1 += c;
        m += 16; bytes -= 16;
    }
    st->h[0]=h0; st->h[1]=h1; st->h[2]=h2;
}

static void poly1305_update(poly1305_state *st, const uint8_t *m, uint32_t bytes) {
    if (st->leftover) {
        uint32_t want = 16 - st->leftover; if (want > bytes) want = bytes;
        for (uint32_t i = 0; i < want; i++) st->buffer[st->leftover+i] = m[i];
        bytes -= want; m += want; st->leftover += want;
        if (st->leftover < 16) return;
        poly1305_blocks(st, st->buffer, 16); st->leftover = 0;
    }
    if (bytes >= 16) {
        uint32_t want = bytes & ~(uint32_t)15;
        poly1305_blocks(st, m, want); m += want; bytes -= want;
    }
    for (uint32_t i = 0; i < bytes; i++) st->buffer[st->leftover+i] = m[i];
    st->leftover += bytes;
}
static void poly1305_finish(poly1305_state *st, uint8_t mac[16]) {
    if (st->leftover) {
        uint32_t i = st->leftover; st->buffer[i++] = 1;
        for (; i < 16; i++) st->buffer[i] = 0;
        st->final = 1; poly1305_blocks(st, st->buffer, 16);
    }
    uint64_t h0=st->h[0], h1=st->h[1], h2=st->h[2], c;
    c=h1>>44; h1&=0xfffffffffff; h2+=c; c=h2>>42; h2&=0x3ffffffffff;
    h0+=c*5; c=h0>>44; h0&=0xfffffffffff; h1+=c; c=h1>>44; h1&=0xfffffffffff;
    h2+=c; c=h2>>42; h2&=0x3ffffffffff; h0+=c*5; c=h0>>44; h0&=0xfffffffffff; h1+=c;
    uint64_t g0=h0+5; c=g0>>44; g0&=0xfffffffffff;
    uint64_t g1=h1+c; c=g1>>44; g1&=0xfffffffffff;
    uint64_t g2=h2+c-((uint64_t)1<<42);
    uint64_t mask=(g2>>63)-1;
    g0&=mask; g1&=mask; g2&=mask;
    mask=~mask; h0=(h0&mask)|g0; h1=(h1&mask)|g1; h2=(h2&mask)|g2;
    uint64_t t0=st->pad[0], t1=st->pad[1];
    h0 += (( t0                    ) & 0xfffffffffff)    ; c=h0>>44; h0&=0xfffffffffff;
    h1 += (((t0>>44)|(t1<<20)) & 0xfffffffffff) + c      ; c=h1>>44; h1&=0xfffffffffff;
    h2 += (((t1>>24)             ) & 0x3ffffffffff) + c  ; h2&=0x3ffffffffff;
    h0 = (h0      ) | (h1 << 44);
    h1 = (h1 >> 20) | (h2 << 24);
    store64(mac+0, h0); store64(mac+8, h1);
}

/* ========= AEAD_CHACHA20_POLY1305 (RFC 8439 §2.8) ========= */
static const uint8_t POLY_ZERO16[16] = {0};
static void poly1305_keygen(const uint8_t key[32], const uint8_t nonce[12], uint8_t polykey[32]) {
    uint8_t block[64]; chacha20_block(key, 0, nonce, block);
    for (int i = 0; i < 32; i++) polykey[i] = block[i];
}
static void aead_seal(const uint8_t key[32], const uint8_t nonce[12],
                      const uint8_t *aad, uint32_t aadlen,
                      const uint8_t *pt, uint32_t ptlen,
                      uint8_t *ct, uint8_t tag[16]) {
    uint8_t polykey[32]; poly1305_keygen(key, nonce, polykey);
    chacha20_xor(key, 1, nonce, pt, ct, ptlen);
    poly1305_state st; poly1305_init(&st, polykey);
    poly1305_update(&st, aad, aadlen);
    if (aadlen % 16) poly1305_update(&st, POLY_ZERO16, 16 - (aadlen % 16));
    poly1305_update(&st, ct, ptlen);
    if (ptlen % 16) poly1305_update(&st, POLY_ZERO16, 16 - (ptlen % 16));
    uint8_t lens[16]; store64(lens, aadlen); store64(lens+8, ptlen);
    poly1305_update(&st, lens, 16);
    poly1305_finish(&st, tag);
}
/* Returns 0 and writes plaintext on tag match, -1 (no plaintext) on failure. */
static int aead_open(const uint8_t key[32], const uint8_t nonce[12],
                     const uint8_t *aad, uint32_t aadlen,
                     const uint8_t *ct, uint32_t ctlen,
                     const uint8_t tag[16], uint8_t *pt) {
    uint8_t polykey[32]; poly1305_keygen(key, nonce, polykey);
    poly1305_state st; poly1305_init(&st, polykey);
    poly1305_update(&st, aad, aadlen);
    if (aadlen % 16) poly1305_update(&st, POLY_ZERO16, 16 - (aadlen % 16));
    poly1305_update(&st, ct, ctlen);
    if (ctlen % 16) poly1305_update(&st, POLY_ZERO16, 16 - (ctlen % 16));
    uint8_t lens[16]; store64(lens, aadlen); store64(lens+8, ctlen);
    poly1305_update(&st, lens, 16);
    uint8_t exp[16]; poly1305_finish(&st, exp);
    uint8_t diff = 0; for (int i = 0; i < 16; i++) diff |= exp[i] ^ tag[i];
    if (diff) return -1;
    chacha20_xor(key, 1, nonce, ct, pt, ctlen);
    return 0;
}

/* ================= X25519 (RFC 7748, TweetNaCl field arithmetic) ================= */
typedef int64_t gf[16];
static const gf X25519_121665 = {0xDB41, 1};
static void car25519(gf o) {
    for (int i = 0; i < 16; i++) {
        o[i] += (1LL << 16);
        int64_t c = o[i] >> 16;
        o[(i+1)*(i<15)] += c - 1 + 37*(c-1)*(i==15);
        o[i] -= c << 16;
    }
}
static void sel25519(gf p, gf q, int b) {
    int64_t c = ~(b - 1);
    for (int i = 0; i < 16; i++) { int64_t t = c & (p[i] ^ q[i]); p[i] ^= t; q[i] ^= t; }
}
static void unpack25519(gf o, const uint8_t *n) {
    for (int i = 0; i < 16; i++) o[i] = n[2*i] + ((int64_t)n[2*i+1] << 8);
    o[15] &= 0x7fff;
}
static void gf_add(gf o, const gf a, const gf b) { for (int i = 0; i < 16; i++) o[i] = a[i] + b[i]; }
static void gf_sub(gf o, const gf a, const gf b) { for (int i = 0; i < 16; i++) o[i] = a[i] - b[i]; }
static void gf_mul(gf o, const gf a, const gf b) {
    int64_t t[31]; for (int i = 0; i < 31; i++) t[i] = 0;
    for (int i = 0; i < 16; i++) for (int j = 0; j < 16; j++) t[i+j] += a[i]*b[j];
    for (int i = 0; i < 15; i++) t[i] += 38*t[i+16];
    for (int i = 0; i < 16; i++) o[i] = t[i];
    car25519(o); car25519(o);
}
static void gf_sq(gf o, const gf a) { gf_mul(o, a, a); }
static void gf_inv(gf o, const gf i) {
    gf c; for (int a = 0; a < 16; a++) c[a] = i[a];
    for (int a = 253; a >= 0; a--) { gf_sq(c, c); if (a != 2 && a != 4) gf_mul(c, c, i); }
    for (int a = 0; a < 16; a++) o[a] = c[a];
}
static void pack25519(uint8_t *o, const gf n) {
    gf m, t; for (int i = 0; i < 16; i++) t[i] = n[i];
    car25519(t); car25519(t); car25519(t);
    for (int j = 0; j < 2; j++) {
        m[0] = t[0] - 0xffed;
        for (int i = 1; i < 15; i++) { m[i] = t[i] - 0xffff - ((m[i-1]>>16)&1); m[i-1] &= 0xffff; }
        m[15] = t[15] - 0x7fff - ((m[14]>>16)&1);
        int b = (m[15]>>16)&1; m[14] &= 0xffff; sel25519(t, m, 1-b);
    }
    for (int i = 0; i < 16; i++) { o[2*i] = (uint8_t)(t[i]&0xff); o[2*i+1] = (uint8_t)(t[i]>>8); }
}

/* Montgomery ladder scalar multiplication (clamped scalar), RFC 7748. */
static void x25519(uint8_t out[32], const uint8_t scalar[32], const uint8_t point[32]) {
    uint8_t z[32]; int64_t x[80]; gf a, b, c, d, e, f;
    for (int i = 0; i < 31; i++) z[i] = scalar[i];
    z[31] = (scalar[31] & 127) | 64; z[0] &= 248;
    unpack25519(x, point);
    for (int i = 0; i < 16; i++) { b[i] = x[i]; d[i] = a[i] = c[i] = 0; }
    a[0] = d[0] = 1;
    for (int i = 254; i >= 0; --i) {
        int64_t r = (z[i>>3] >> (i&7)) & 1;
        sel25519(a, b, r); sel25519(c, d, r);
        gf_add(e, a, c); gf_sub(a, a, c); gf_add(c, b, d); gf_sub(b, b, d);
        gf_sq(d, e); gf_sq(f, a); gf_mul(a, c, a); gf_mul(c, b, e);
        gf_add(e, a, c); gf_sub(a, a, c); gf_sq(b, a); gf_sub(c, d, f);
        gf_mul(a, c, X25519_121665); gf_add(a, a, d); gf_mul(c, c, a); gf_mul(a, d, f);
        gf_mul(d, b, x); gf_sq(b, e); sel25519(a, b, r); sel25519(c, d, r);
    }
    for (int i = 0; i < 16; i++) { x[i+16]=a[i]; x[i+32]=c[i]; x[i+48]=b[i]; x[i+64]=d[i]; }
    gf_inv(x+32, x+32);
    gf_mul(x+16, x+16, x+32);
    pack25519(out, x+16);
}
static const uint8_t X25519_BASEPOINT[32] = {9};
static void x25519_base(uint8_t out[32], const uint8_t scalar[32]) {
    x25519(out, scalar, X25519_BASEPOINT);
}
#endif /* SUTRA_TLS_CRYPTO_H */
