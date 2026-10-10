/* user/tls_ec.h — freestanding ECDSA signature *verification* for TLS cert chains.
 *
 * Verify-only (no keygen, no signing). Two curves, because that is what the real
 * chains use: NIST P-256 (secp256r1) and P-384 (secp384r1) — example.com's chain is
 * entirely ECDSA over these two (leaf P-256/SHA-256, CAs P-256&P-384/SHA-384). No RSA.
 *
 * Generic fixed-width bignum (<=6 uint64 limbs = 384 bits), Montgomery arithmetic with
 * runtime-computed constants (n0inv via Newton, R^2 via doubling — no hand-typed magic
 * constants to get wrong), short-Weierstrass points in Jacobian coordinates (a = -3 for
 * both curves → fast doubling). Pure integer, __int128 for 64x64 products; fits the
 * no-SSE USER_CFLAGS. Curve parameters are stored as big-endian hex and parsed at init,
 * so limb order can't be fat-fingered. Proven in tls_ec_selftest() against an
 * openssl-generated signature (see tests/host/test_tls_ec.c).
 */
#ifndef SUTRA_TLS_EC_H
#define SUTRA_TLS_EC_H
#include <stdint.h>
#include "tls_crypto.h"          /* sha256/sha384/sha512 for the message digest */

#define EC_LIMBS 6               /* 6*64 = 384 bits, enough for P-384 */

typedef struct { uint64_t v[EC_LIMBS]; } bn;

static void bn_zero(bn *a) { for (int i = 0; i < EC_LIMBS; i++) a->v[i] = 0; }
static void bn_copy(bn *d, const bn *s) { for (int i = 0; i < EC_LIMBS; i++) d->v[i] = s->v[i]; }
static int  bn_is_zero(const bn *a) { uint64_t x = 0; for (int i = 0; i < EC_LIMBS; i++) x |= a->v[i]; return x == 0; }
static void bn_set_u64(bn *a, uint64_t x) { bn_zero(a); a->v[0] = x; }
static int  bn_eq(const bn *a, const bn *b) { for (int i = 0; i < EC_LIMBS; i++) if (a->v[i] != b->v[i]) return 0; return 1; }

/* compare: -1 if a<b, 0 if equal, 1 if a>b */
static int bn_cmp(const bn *a, const bn *b) {
    for (int i = EC_LIMBS - 1; i >= 0; i--) {
        if (a->v[i] < b->v[i]) return -1;
        if (a->v[i] > b->v[i]) return 1;
    }
    return 0;
}
/* d = a + b, returns carry-out */
static uint64_t bn_add(bn *d, const bn *a, const bn *b) {
    unsigned __int128 c = 0;
    for (int i = 0; i < EC_LIMBS; i++) { c += (unsigned __int128)a->v[i] + b->v[i]; d->v[i] = (uint64_t)c; c >>= 64; }
    return (uint64_t)c;
}
/* d = a - b, returns borrow-out */
static uint64_t bn_sub(bn *d, const bn *a, const bn *b) {
    unsigned __int128 br = 0;
    for (int i = 0; i < EC_LIMBS; i++) {
        unsigned __int128 t = (unsigned __int128)a->v[i] - b->v[i] - br;
        d->v[i] = (uint64_t)t; br = (t >> 64) & 1;
    }
    return (uint64_t)br;
}
/* parse big-endian bytes into a bn. Bytes whose target limb would fall outside
 * v[EC_LIMBS] are dropped rather than written: `len` can be attacker-controlled
 * (an ECDSA r/s integer straight out of a DER cert/CertificateVerify), so an
 * unbounded write here is a remote stack smash. Dropping the high bytes yields a
 * truncated value that fails the subsequent range/equality checks — fail-closed. */
static void bn_from_be(bn *a, const uint8_t *b, uint32_t len) {
    bn_zero(a);
    for (uint32_t i = 0; i < len; i++) {
        uint32_t byte = len - 1 - i;               /* byte position from LSB */
        if (byte / 8 >= EC_LIMBS) continue;        /* would overflow v[] — drop */
        a->v[byte / 8] |= (uint64_t)b[i] << ((byte % 8) * 8);
    }
}
/* hex helper for parsing curve constants */
static void bn_from_hex(bn *a, const char *h) {
    uint8_t tmp[EC_LIMBS * 8]; uint32_t n = 0;
    for (; h[0] && h[1]; h += 2) {
        int hi = (h[0] <= '9') ? h[0]-'0' : (h[0]|32)-'a'+10;
        int lo = (h[1] <= '9') ? h[1]-'0' : (h[1]|32)-'a'+10;
        tmp[n++] = (uint8_t)((hi<<4)|lo);
    }
    bn_from_be(a, tmp, n);
}

/* ---- Montgomery arithmetic mod m (odd modulus), s limbs ---- */
/* n0 = -m^-1 mod 2^64, via Newton's iteration (m odd) */
static uint64_t mont_n0(uint64_t m0) {
    uint64_t x = m0;                     /* x = m0^-1 mod 2^3 seed (m0 odd) */
    for (int i = 0; i < 5; i++) x *= 2 - m0 * x;   /* lifts to mod 2^64 */
    return (uint64_t)(-x);
}
/* out = a*b*R^-1 mod m  (CIOS). a,b < m. */
static void mont_mul(bn *out, const bn *a, const bn *b, const bn *m, uint64_t n0, int s) {
    uint64_t t[EC_LIMBS + 2];
    for (int i = 0; i <= s + 1; i++) t[i] = 0;
    for (int i = 0; i < s; i++) {
        unsigned __int128 C = 0;
        for (int j = 0; j < s; j++) {
            unsigned __int128 x = (unsigned __int128)a->v[j] * b->v[i] + t[j] + (uint64_t)C;
            t[j] = (uint64_t)x; C = x >> 64;
        }
        unsigned __int128 sum = (unsigned __int128)t[s] + (uint64_t)C;
        t[s] = (uint64_t)sum; t[s+1] = (uint64_t)(sum >> 64);
        uint64_t mm = (uint64_t)((unsigned __int128)t[0] * n0);
        unsigned __int128 x0 = (unsigned __int128)mm * m->v[0] + t[0];
        C = x0 >> 64;
        for (int j = 1; j < s; j++) {
            unsigned __int128 x = (unsigned __int128)mm * m->v[j] + t[j] + (uint64_t)C;
            t[j-1] = (uint64_t)x; C = x >> 64;
        }
        unsigned __int128 s2 = (unsigned __int128)t[s] + (uint64_t)C;
        t[s-1] = (uint64_t)s2; t[s] = t[s+1] + (uint64_t)(s2 >> 64);
    }
    /* Final reduction: T = { t[s], t[s-1..0] } is < 2m. Subtract m over exactly
       s limbs and fold in the CIOS overflow word t[s]; zero the unused upper
       limbs so the result stays canonical when s < EC_LIMBS (the old code did
       bn_sub over all EC_LIMBS and dropped t[s], which wrapped at 2^384 and left
       0xff.. in limbs s..EC_LIMBS-1 for P-256). */
    bn tb; bn_zero(&tb); for (int i = 0; i < s; i++) tb.v[i] = t[i];
    bn sub; bn_zero(&sub);
    unsigned __int128 br = 0;
    for (int i = 0; i < s; i++) {
        unsigned __int128 x = (unsigned __int128)t[i] - m->v[i] - br;
        sub.v[i] = (uint64_t)x; br = (x >> 64) & 1;
    }
    unsigned __int128 xs = (unsigned __int128)t[s] - br;   /* m has no limb s */
    if (((xs >> 64) & 1) == 0) bn_copy(out, &sub);         /* T >= m: subtract */
    else bn_copy(out, &tb);                                 /* T <  m */
}

/* R^2 mod m, computed by doubling (R = 2^(64*s)); avoids a hand-typed constant. */
static void mont_r2(bn *out, const bn *m, int s) {
    bn r; bn_set_u64(&r, 1);                 /* start at 1, double 2*64*s times mod m */
    int bits = 2 * 64 * s;
    for (int i = 0; i < bits; i++) {
        bn t; uint64_t c = bn_add(&t, &r, &r);
        bn sub; uint64_t br = bn_sub(&sub, &t, m);
        if (c || br == 0) bn_copy(&r, &sub); else bn_copy(&r, &t);
    }
    bn_copy(out, &r);
}
/* modular add/sub mod m (inputs < m) */
static void mod_add(bn *out, const bn *a, const bn *b, const bn *m) {
    bn t; uint64_t c = bn_add(&t, a, b);
    bn sub; uint64_t br = bn_sub(&sub, &t, m);
    if (c || br == 0) bn_copy(out, &sub); else bn_copy(out, &t);
}
static void mod_sub(bn *out, const bn *a, const bn *b, const bn *m) {
    bn t; uint64_t br = bn_sub(&t, a, b);
    if (br) { bn t2; bn_add(&t2, &t, m); bn_copy(out, &t2); } else bn_copy(out, &t);
}
/* reduce a (< 2m, i.e. one conditional subtract) mod m */
static void mod_once(bn *out, const bn *a, const bn *m) {
    bn sub; uint64_t br = bn_sub(&sub, a, m);
    if (br == 0) bn_copy(out, &sub); else bn_copy(out, a);
}

/* Montgomery domain conversions given r2 = R^2 mod m */
static void to_mont(bn *out, const bn *a, const bn *m, uint64_t n0, const bn *r2, int s) {
    mont_mul(out, a, r2, m, n0, s);
}
static void from_mont(bn *out, const bn *a, const bn *m, uint64_t n0, int s) {
    bn one; bn_set_u64(&one, 1); mont_mul(out, a, &one, m, n0, s);
}
/* modular inverse via Fermat: a^(m-2) mod m, all in Montgomery form. */
static void mont_inv(bn *out, const bn *a_m, const bn *m, uint64_t n0, const bn *r2, int s) {
    bn e; bn two; bn_set_u64(&two, 2); bn_sub(&e, m, &two);   /* exponent = m-2 */
    bn result; to_mont(&result, &(bn){{1,0,0,0,0,0}}, m, n0, r2, s);  /* mont(1) */
    bn base; bn_copy(&base, a_m);
    for (int i = s * 64 - 1; i >= 0; i--) {
        mont_mul(&result, &result, &result, m, n0, s);
        if ((e.v[i / 64] >> (i % 64)) & 1) mont_mul(&result, &result, &base, m, n0, s);
    }
    bn_copy(out, &result);
}

/* ---- curve + Jacobian points ---- */
typedef struct {
    int s;                    /* limbs in use: 4 (P-256) or 6 (P-384) */
    int bytes;                /* field/order byte length: 32 or 48 */
    bn p, n;                  /* field prime, group order */
    uint64_t p_n0, n_n0;      /* -m^-1 mod 2^64 for p and n */
    bn p_r2, n_r2;            /* R^2 mod p, R^2 mod n */
    bn gx, gy;                /* base point in Montgomery-mod-p form */
    bn one_p;                 /* mont(1) mod p (used as Z for affine input) */
} ec_curve;

typedef struct { bn X, Y, Z; } ec_pt;     /* Jacobian, coords in Montgomery-mod-p */

static int ec_pt_is_inf(const ec_pt *P) { return bn_is_zero(&P->Z); }

/* field ops mod p (Montgomery) */
#define FADD(o,a,b) mod_add(o,a,b,&cv->p)
#define FSUB(o,a,b) mod_sub(o,a,b,&cv->p)
#define FMUL(o,a,b) mont_mul(o,a,b,&cv->p,cv->p_n0,cv->s)

/* R = 2*P  (a = -3 doubling, Jacobian) */
static void ec_dbl(const ec_curve *cv, ec_pt *R, const ec_pt *P) {
    if (ec_pt_is_inf(P)) { *R = *P; return; }
    bn delta, gamma, beta, alpha, t1, t2, x3, y3, z3;
    FMUL(&delta, &P->Z, &P->Z);            /* delta = Z^2 */
    FMUL(&gamma, &P->Y, &P->Y);            /* gamma = Y^2 */
    FMUL(&beta,  &P->X, &gamma);           /* beta  = X*gamma */
    FSUB(&t1, &P->X, &delta); FADD(&t2, &P->X, &delta);
    FMUL(&alpha, &t1, &t2);                /* (X-delta)(X+delta) */
    FADD(&t1, &alpha, &alpha); FADD(&alpha, &t1, &alpha);   /* alpha *= 3 */
    FMUL(&x3, &alpha, &alpha);             /* alpha^2 */
    FADD(&t1, &beta, &beta); FADD(&t1, &t1, &t1); FADD(&t1, &t1, &t1); /* 8*beta */
    FSUB(&x3, &x3, &t1);                    /* X3 = alpha^2 - 8*beta */
    FADD(&t1, &P->Y, &P->Z); FMUL(&t1, &t1, &t1);          /* (Y+Z)^2 */
    FSUB(&t1, &t1, &gamma); FSUB(&z3, &t1, &delta);        /* Z3 */
    FADD(&t1, &beta, &beta); FADD(&t1, &t1, &t1);          /* 4*beta */
    FSUB(&t1, &t1, &x3); FMUL(&y3, &alpha, &t1);           /* alpha*(4beta-X3) */
    FMUL(&t2, &gamma, &gamma);             /* gamma^2 */
    FADD(&t1, &t2, &t2); FADD(&t1, &t1, &t1); FADD(&t1, &t1, &t1);  /* 8*gamma^2 */
    FSUB(&y3, &y3, &t1);                    /* Y3 */
    bn_copy(&R->X, &x3); bn_copy(&R->Y, &y3); bn_copy(&R->Z, &z3);
}

/* R = P + Q  (general Jacobian addition; handles infinities and P==Q) */
static void ec_add(const ec_curve *cv, ec_pt *R, const ec_pt *P, const ec_pt *Q) {
    if (ec_pt_is_inf(P)) { *R = *Q; return; }
    if (ec_pt_is_inf(Q)) { *R = *P; return; }
    bn z1z1, z2z2, u1, u2, s1, s2, h, i, j, r, v, t1, x3, y3, z3;
    FMUL(&z1z1, &P->Z, &P->Z); FMUL(&z2z2, &Q->Z, &Q->Z);
    FMUL(&u1, &P->X, &z2z2);  FMUL(&u2, &Q->X, &z1z1);
    FMUL(&s1, &P->Y, &Q->Z);  FMUL(&s1, &s1, &z2z2);
    FMUL(&s2, &Q->Y, &P->Z);  FMUL(&s2, &s2, &z1z1);
    if (bn_eq(&u1, &u2)) {
        if (bn_eq(&s1, &s2)) { ec_dbl(cv, R, P); return; }
        bn_zero(&R->Z); return;                 /* P + (-P) = infinity */
    }
    FSUB(&h, &u2, &u1);
    FADD(&t1, &h, &h); FMUL(&i, &t1, &t1);       /* I = (2H)^2 */
    FMUL(&j, &h, &i);                            /* J = H*I */
    FSUB(&t1, &s2, &s1); FADD(&r, &t1, &t1);     /* r = 2(S2-S1) */
    FMUL(&v, &u1, &i);
    FMUL(&x3, &r, &r); FSUB(&x3, &x3, &j);
    FADD(&t1, &v, &v); FSUB(&x3, &x3, &t1);      /* X3 = r^2 - J - 2V */
    FSUB(&t1, &v, &x3); FMUL(&y3, &r, &t1);
    FMUL(&t1, &s1, &j); FADD(&t1, &t1, &t1);     /* 2*S1*J */
    FSUB(&y3, &y3, &t1);                         /* Y3 */
    FADD(&t1, &P->Z, &Q->Z); FMUL(&t1, &t1, &t1);
    FSUB(&t1, &t1, &z1z1); FSUB(&t1, &t1, &z2z2);
    FMUL(&z3, &t1, &h);                          /* Z3 */
    bn_copy(&R->X, &x3); bn_copy(&R->Y, &y3); bn_copy(&R->Z, &z3);
}

/* R = k*P  (double-and-add, MSB first; k is a plain integer < n) */
static void ec_mul(const ec_curve *cv, ec_pt *R, const bn *k, const ec_pt *P) {
    ec_pt acc; bn_zero(&acc.X); bn_zero(&acc.Y); bn_zero(&acc.Z);  /* infinity */
    for (int i = cv->s * 64 - 1; i >= 0; i--) {
        ec_dbl(cv, &acc, &acc);
        if ((k->v[i / 64] >> (i % 64)) & 1) ec_add(cv, &acc, &acc, P);
    }
    *R = acc;
}

/* Build a curve descriptor from big-endian hex constants. */
static void ec_curve_build(ec_curve *cv, int s, int bytes,
                           const char *php, const char *phn,
                           const char *pgx, const char *pgy) {
    cv->s = s; cv->bytes = bytes;
    bn_from_hex(&cv->p, php); bn_from_hex(&cv->n, phn);
    cv->p_n0 = mont_n0(cv->p.v[0]); cv->n_n0 = mont_n0(cv->n.v[0]);
    mont_r2(&cv->p_r2, &cv->p, s); mont_r2(&cv->n_r2, &cv->n, s);
    bn gx, gy; bn_from_hex(&gx, pgx); bn_from_hex(&gy, pgy);
    to_mont(&cv->gx, &gx, &cv->p, cv->p_n0, &cv->p_r2, s);
    to_mont(&cv->gy, &gy, &cv->p, cv->p_n0, &cv->p_r2, s);
    bn one; bn_set_u64(&one, 1); to_mont(&cv->one_p, &one, &cv->p, cv->p_n0, &cv->p_r2, s);
}
static void ec_p256(ec_curve *cv) {
    ec_curve_build(cv, 4, 32,
        "ffffffff00000001000000000000000000000000ffffffffffffffffffffffff",
        "ffffffff00000000ffffffffffffffffbce6faada7179e84f3b9cac2fc632551",
        "6b17d1f2e12c4247f8bce6e563a440f277037d812deb33a0f4a13945d898c296",
        "4fe342e2fe1a7f9b8ee7eb4a7c0f9e162bce33576b315ececbb6406837bf51f5");
}
static void ec_p384(ec_curve *cv) {
    ec_curve_build(cv, 6, 48,
        "fffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffe"
        "ffffffff0000000000000000ffffffff",
        "ffffffffffffffffffffffffffffffffffffffffffffffffc7634d81f4372ddf"
        "581a0db248b0a77aecec196accc52973",
        "aa87ca22be8b05378eb1c71ef320ad746e1d3b628ba79b9859f741e082542a38"
        "5502f25dbf55296c3a545e3872760ab7",
        "3617de4a96262c6f5d9e98bf9292dc29f8f41dbd289a147ce9da3113b5f0b8c0"
        "0a60b1ce1d7e819d7a431d7c90ea0e5f");
}

/* ECDSA verify.  qx/qy = uncompressed pubkey coords (cv->bytes each, big-endian);
 * hash/hlen = the message digest; r_be/s_be = signature integers (big-endian, any
 * length up to cv->bytes). Returns 1 iff the signature is valid, 0 otherwise. */
static int ecdsa_verify(const ec_curve *cv, const uint8_t *qx, const uint8_t *qy,
                        const uint8_t *hash, uint32_t hlen,
                        const uint8_t *r_be, uint32_t rlen,
                        const uint8_t *s_be, uint32_t slen) {
    /* rlen/slen are DER-supplied by the peer. A valid signature integer is at
     * most cv->bytes (<= EC_LIMBS*8); reject anything longer at the boundary
     * (bn_from_be also drops over-range bytes, but failing here is explicit and
     * saves the work). */
    if (rlen > (uint32_t)cv->bytes || slen > (uint32_t)cv->bytes) return 0;
    bn r, s; bn_from_be(&r, r_be, rlen); bn_from_be(&s, s_be, slen);
    if (bn_is_zero(&r) || bn_is_zero(&s)) return 0;
    if (bn_cmp(&r, &cv->n) >= 0 || bn_cmp(&s, &cv->n) >= 0) return 0;

    /* e = leftmost cv->bytes of hash (order bit length is a byte multiple here), mod n */
    uint32_t use = hlen < (uint32_t)cv->bytes ? hlen : (uint32_t)cv->bytes;
    bn e; bn_from_be(&e, hash, use);
    { bn t; mod_once(&t, &e, &cv->n); bn_copy(&e, &t); }

    /* w = s^-1 mod n; u1 = e*w mod n; u2 = r*w mod n  (Montgomery mod n) */
    bn sm, wm, em, rm, u1m, u2m, u1, u2;
    to_mont(&sm, &s, &cv->n, cv->n_n0, &cv->n_r2, cv->s);
    mont_inv(&wm, &sm, &cv->n, cv->n_n0, &cv->n_r2, cv->s);
    to_mont(&em, &e, &cv->n, cv->n_n0, &cv->n_r2, cv->s);
    to_mont(&rm, &r, &cv->n, cv->n_n0, &cv->n_r2, cv->s);
    mont_mul(&u1m, &em, &wm, &cv->n, cv->n_n0, cv->s);
    mont_mul(&u2m, &rm, &wm, &cv->n, cv->n_n0, cv->s);
    from_mont(&u1, &u1m, &cv->n, cv->n_n0, cv->s);
    from_mont(&u2, &u2m, &cv->n, cv->n_n0, cv->s);

    /* R = u1*G + u2*Q */
    ec_pt G, Q, A, B, Rp;
    bn_copy(&G.X, &cv->gx); bn_copy(&G.Y, &cv->gy); bn_copy(&G.Z, &cv->one_p);
    { bn t; bn_from_be(&t, qx, cv->bytes); to_mont(&Q.X, &t, &cv->p, cv->p_n0, &cv->p_r2, cv->s);
      bn_from_be(&t, qy, cv->bytes); to_mont(&Q.Y, &t, &cv->p, cv->p_n0, &cv->p_r2, cv->s); }
    bn_copy(&Q.Z, &cv->one_p);
    ec_mul(cv, &A, &u1, &G); ec_mul(cv, &B, &u2, &Q); ec_add(cv, &Rp, &A, &B);
    if (ec_pt_is_inf(&Rp)) return 0;

    /* x1 = Rp.X / Rp.Z^2  (affine x), then compare (x1 mod n) == r */
    bn zinv, zinv2, x1m, x1;
    mont_inv(&zinv, &Rp.Z, &cv->p, cv->p_n0, &cv->p_r2, cv->s);
    FMUL(&zinv2, &zinv, &zinv); FMUL(&x1m, &Rp.X, &zinv2);
    from_mont(&x1, &x1m, &cv->p, cv->p_n0, cv->s);
    { bn t; mod_once(&t, &x1, &cv->n); bn_copy(&x1, &t); }   /* x1 mod n (p<2n) */
    return bn_eq(&x1, &r);
}
#endif /* SUTRA_TLS_EC_H */




