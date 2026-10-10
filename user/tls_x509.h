/* user/tls_x509.h — minimal X.509/DER validation for TLS 1.3 cert chains.
 *
 * Verify-only, ECDSA-only (P-256 & P-384, SHA-256/384), because the chains SUTRA
 * targets are all-ECDSA (example.com: leaf P-256/SHA256, CAs P-256&P-384/SHA384,
 * pinned root P-384). No RSA, no P-521 — those fail closed. This parses just enough
 * DER to pull, per cert: the raw TBSCertificate (the signed bytes), the outer
 * signature (ecdsa OID -> hash, BIT STRING -> DER SEQ{r,s}), the SPKI (curve OID +
 * uncompressed EC point), and for the leaf the SAN dNSNames + validity dates.
 *
 * Trust = signature verification against a small PINNED root set (below). A chain is
 * valid iff: leaf<-cert[1]<-...<-cert[k] each link's sig verifies under the next
 * cert's key, cert[k]'s sig verifies under some pinned root's key, the leaf SAN
 * matches the host, and now() is within the leaf validity window. Any miss -> 0.
 */
#ifndef SUTRA_TLS_X509_H
#define SUTRA_TLS_X509_H
#include <stdint.h>
#include "tls_ec.h"       /* ecdsa_verify + ec_p256/ec_p384 */

#define X509_MAX_CERTS 5

typedef struct {
    const uint8_t *tbs; uint32_t tbs_len;   /* signed region (DER TBSCertificate) */
    int sig_hash;                           /* 256 | 384 | 512 (0 = unsupported) */
    const uint8_t *r; uint32_t rlen;        /* signature r, big-endian */
    const uint8_t *s; uint32_t slen;        /* signature s, big-endian */
    int curve;                              /* subject pubkey curve: 256 | 384 */
    uint8_t qx[48], qy[48]; uint32_t qlen;  /* subject pubkey point (32 or 48) */
    const uint8_t *san; uint32_t san_len;   /* raw GeneralNames content (leaf) */
    uint64_t not_before, not_after;         /* YYYYMMDDHHMMSS (leaf) */
} x509_cert;

/* ---- DER TLV cursor ---- */
typedef struct { const uint8_t *p, *end; } der;
static int der_tlv(der *d, uint8_t *tag, const uint8_t **vc, uint32_t *vl) {
    if (d->p >= d->end) return -1;
    *tag = *d->p++;
    if (d->p >= d->end) return -1;
    uint32_t l = *d->p++;
    if (l & 0x80) {
        int nb = (int)(l & 0x7f);
        if (nb == 0 || nb > 4) return -1;
        l = 0;
        for (int i = 0; i < nb; i++) { if (d->p >= d->end) return -1; l = (l << 8) | *d->p++; }
    }
    if ((uint32_t)(d->end - d->p) < l) return -1;
    *vc = d->p; *vl = l; d->p += l;
    return 0;
}
/* ---- OID value bytes (der_tlv yields content only, so no 06 LL prefix) ---- */
static const uint8_t OID_P256[]    = {0x2A,0x86,0x48,0xCE,0x3D,0x03,0x01,0x07};
static const uint8_t OID_P384[]    = {0x2B,0x81,0x04,0x00,0x22};
static const uint8_t OID_ECSIG256[]= {0x2A,0x86,0x48,0xCE,0x3D,0x04,0x03,0x02};
static const uint8_t OID_ECSIG384[]= {0x2A,0x86,0x48,0xCE,0x3D,0x04,0x03,0x03};
static const uint8_t OID_ECSIG512[]= {0x2A,0x86,0x48,0xCE,0x3D,0x04,0x03,0x04};
static const uint8_t OID_SAN[]     = {0x55,0x1D,0x11};

static int oid_is(const uint8_t *p, uint32_t n, const uint8_t *o, uint32_t ol) {
    if (n != ol) return 0;
    for (uint32_t i = 0; i < n; i++) if (p[i] != o[i]) return 0;
    return 1;
}

/* Time (UTCTime YYMMDDHHMMSSZ | GeneralizedTime YYYYMMDDHHMMSSZ) -> YYYYMMDDHHMMSS. */
static uint64_t x509_time(uint8_t tag, const uint8_t *v, uint32_t n) {
    uint32_t yy, off;
    if (tag == 0x17 && n >= 12) {                 /* UTCTime: 2-digit year */
        uint32_t y = (v[0]-'0')*10 + (v[1]-'0');
        yy = (y >= 50) ? 1900 + y : 2000 + y; off = 2;
    } else if (tag == 0x18 && n >= 14) {          /* GeneralizedTime: 4-digit */
        yy = (v[0]-'0')*1000+(v[1]-'0')*100+(v[2]-'0')*10+(v[3]-'0'); off = 4;
    } else return 0;
    uint64_t r = yy;
    for (int i = 0; i < 5; i++) {                 /* MM DD HH MM SS */
        r = r*100 + (uint64_t)((v[off]-'0')*10 + (v[off+1]-'0')); off += 2;
    }
    return r;                                     /* YYYYMMDDHHMMSS */
}

/* Pull curve + uncompressed point from a subjectPublicKeyInfo SEQUENCE content. */
static int x509_spki(const uint8_t *v, uint32_t n, x509_cert *c) {
    der d = {v, v+n}; uint8_t t; const uint8_t *a; uint32_t al;
    if (der_tlv(&d, &t, &a, &al) || t != 0x30) return -1;   /* AlgorithmIdentifier */
    der ad = {a, a+al}; uint8_t t2; const uint8_t *o; uint32_t ol;
    if (der_tlv(&ad, &t2, &o, &ol)) return -1;              /* ecPublicKey OID (skip) */
    if (der_tlv(&ad, &t2, &o, &ol) || t2 != 0x06) return -1;/* named-curve OID */
    if (oid_is(o, ol, OID_P256, sizeof OID_P256)) { c->curve = 256; c->qlen = 32; }
    else if (oid_is(o, ol, OID_P384, sizeof OID_P384)) { c->curve = 384; c->qlen = 48; }
    else return -1;
    uint8_t tb; const uint8_t *pt; uint32_t pl;
    if (der_tlv(&d, &tb, &pt, &pl) || tb != 0x03) return -1;/* BIT STRING */
    if (pl < 2 + 2*c->qlen || pt[0] != 0x00 || pt[1] != 0x04) return -1; /* uncompressed */
    for (uint32_t i = 0; i < c->qlen; i++) { c->qx[i] = pt[2+i]; c->qy[i] = pt[2+c->qlen+i]; }
    return 0;
}
/* ecdsa-with-SHAxxx AlgorithmIdentifier SEQUENCE content -> hash size (0=unsupported) */
static int x509_sigalg_hash(const uint8_t *v, uint32_t n) {
    der d = {v, v+n}; uint8_t t; const uint8_t *o; uint32_t ol;
    if (der_tlv(&d, &t, &o, &ol) || t != 0x06) return 0;
    if (oid_is(o, ol, OID_ECSIG256, sizeof OID_ECSIG256)) return 256;
    if (oid_is(o, ol, OID_ECSIG384, sizeof OID_ECSIG384)) return 384;
    if (oid_is(o, ol, OID_ECSIG512, sizeof OID_ECSIG512)) return 512;
    return 0;
}

/* Parse a bare DER ECDSA-Sig-Value SEQUENCE{ INTEGER r, INTEGER s } into c->r/c->s.
 * Used both by the cert signatureValue (after its BIT STRING pad) and by the TLS 1.3
 * CertificateVerify signature (which is this SEQUENCE directly, no BIT STRING). */
static int x509_sig_rs_der(const uint8_t *seq_der, uint32_t n, x509_cert *c) {
    der d = {seq_der, seq_der+n}; uint8_t t; const uint8_t *seq; uint32_t sl;
    if (der_tlv(&d, &t, &seq, &sl) || t != 0x30) return -1;
    der sd = {seq, seq+sl}; const uint8_t *ri, *si; uint32_t rl, sil; uint8_t ti;
    if (der_tlv(&sd, &ti, &ri, &rl) || ti != 0x02) return -1;
    if (der_tlv(&sd, &ti, &si, &sil) || ti != 0x02) return -1;
    while (rl > 1 && ri[0] == 0x00) { ri++; rl--; }         /* strip sign padding */
    while (sil > 1 && si[0] == 0x00) { si++; sil--; }
    c->r = ri; c->rlen = rl; c->s = si; c->slen = sil;
    return 0;
}

/* signatureValue BIT STRING content (0x00 pad || DER SEQ{INTEGER r, INTEGER s}) */
static int x509_sig_rs(const uint8_t *bs, uint32_t bl, x509_cert *c) {
    if (bl < 1 || bs[0] != 0x00) return -1;                 /* unused-bits byte = 0 */
    return x509_sig_rs_der(bs + 1, bl - 1, c);
}

/* Parse one DER certificate. want_leaf -> also extract validity + SAN. */
static int x509_parse(const uint8_t *der_c, uint32_t len, int want_leaf, x509_cert *c) {
    c->san = 0; c->san_len = 0; c->not_before = c->not_after = 0;
    der top = {der_c, der_c+len}; uint8_t t; const uint8_t *cv; uint32_t cl;
    if (der_tlv(&top, &t, &cv, &cl) || t != 0x30) return -1;         /* Certificate */
    der cert = {cv, cv+cl};
    const uint8_t *tbs_start = cert.p;
    uint8_t tt; const uint8_t *tv; uint32_t tl;
    if (der_tlv(&cert, &tt, &tv, &tl) || tt != 0x30) return -1;      /* TBSCertificate */
    c->tbs = tbs_start; c->tbs_len = (uint32_t)(cert.p - tbs_start);
    const uint8_t *sa; uint32_t sal; uint8_t sat;
    if (der_tlv(&cert, &sat, &sa, &sal) || sat != 0x30) return -1;   /* signatureAlgorithm */
    c->sig_hash = x509_sigalg_hash(sa, sal);
    const uint8_t *sv; uint32_t svl; uint8_t svt;
    if (der_tlv(&cert, &svt, &sv, &svl) || svt != 0x03) return -1;   /* signatureValue */
    if (x509_sig_rs(sv, svl, c)) return -1;

    /* walk TBSCertificate fields */
    der tb = {tv, tv+tl}; uint8_t ft; const uint8_t *fv; uint32_t fl;
    if (der_tlv(&tb, &ft, &fv, &fl)) return -1;                     /* [0] version or serial */
    if (ft == 0xA0) { if (der_tlv(&tb, &ft, &fv, &fl)) return -1; } /* serialNumber */
    if (der_tlv(&tb, &ft, &fv, &fl)) return -1;                    /* signature alg */
    if (der_tlv(&tb, &ft, &fv, &fl)) return -1;                    /* issuer */
    const uint8_t *valv; uint32_t vall; uint8_t valt;
    if (der_tlv(&tb, &valt, &valv, &vall) || valt != 0x30) return -1; /* validity */
    if (want_leaf) {
        der vd = {valv, valv+vall}; uint8_t nt; const uint8_t *nv; uint32_t nl;
        if (der_tlv(&vd, &nt, &nv, &nl)) return -1;
        c->not_before = x509_time(nt, nv, nl);
        if (der_tlv(&vd, &nt, &nv, &nl)) return -1;
        c->not_after  = x509_time(nt, nv, nl);
    }
    if (der_tlv(&tb, &ft, &fv, &fl)) return -1;                    /* subject */
    const uint8_t *spki; uint32_t spkil; uint8_t spkit;
    if (der_tlv(&tb, &spkit, &spki, &spkil) || spkit != 0x30) return -1;
    if (x509_spki(spki, spkil, c)) return -1;
    if (want_leaf) {                                               /* extensions [3] -> SAN */
        while (der_tlv(&tb, &ft, &fv, &fl) == 0) {
            if (ft != 0xA3) continue;
            der ex = {fv, fv+fl}; uint8_t et; const uint8_t *ev; uint32_t el;
            if (der_tlv(&ex, &et, &ev, &el) || et != 0x30) return -1;   /* SEQ OF Extension */
            der exs = {ev, ev+el};
            while (der_tlv(&exs, &et, &ev, &el) == 0) {                 /* each Extension */
                if (et != 0x30) continue;
                der one = {ev, ev+el}; uint8_t ot; const uint8_t *ov; uint32_t ol;
                if (der_tlv(&one, &ot, &ov, &ol) || ot != 0x06) continue;
                if (!oid_is(ov, ol, OID_SAN, sizeof OID_SAN)) continue;
                if (der_tlv(&one, &ot, &ov, &ol)) continue;            /* critical? or OCTET */
                if (ot == 0x01) { if (der_tlv(&one, &ot, &ov, &ol)) continue; }
                if (ot != 0x04) continue;                              /* extnValue OCTET STRING */
                der san = {ov, ov+ol}; uint8_t st; const uint8_t *sanv; uint32_t sanl;
                if (der_tlv(&san, &st, &sanv, &sanl) || st != 0x30) continue;
                c->san = sanv; c->san_len = sanl;                      /* GeneralNames content */
            }
        }
    }
    return 0;
}
/* ---- pinned trust anchors (all P-384 ECC roots, uncompressed point split x||y).
 * These are the roots the target chains terminate at; a chain that doesn't verify
 * up to one of these is rejected. Extracted from the system CA bundle (see the host
 * test). Add more roots here as needed — pinning IS the trust decision. */
typedef struct { int curve; const char *qx_hex, *qy_hex; } trust_anchor;
static const trust_anchor TRUST[] = {
  /* SSL.com TLS ECC Root CA 2022 (example.com chain) */
  {384,"45293573fac2b823ce147da8b14da05b36ee2a2c53c3600935b224662669c0b395d65d9240190ec6a51370f4ef125128",
       "5de7ccbdf93c85c1cf9490c92bce9242585967fd942710648c4f04b14d49e47b4f9bf5e708f80388f7a7c3924b195481"},
  /* GTS Root R4 (Google) */
  {384,"f37473a7688b60ae43b835c581307b4b499dfbc161cee6de46bd6bd5611835ae40dd73f78991305aeb3cee857ca2407",
       "63ba9c6b847d82ae792916a73e9b172399f299fa298d35f5e5886650fa1846506d1dc8bc9c773c88c6a2fe5c4abd11d8a"},
  /* GlobalSign ECC Root CA - R5 */
  {384,"47450e96fb7d5dbfe939d121f89f0bb6d57b1e923a48591cf062312dc07a28fe1aa75cb3b6cc97e745d458fad1776d43",
       "a2c08765340a1f7addeb3c33a1c59d4da46f4195387fc91e84ebd19e49928794870c3a854a669f9d59934d976106864a"},
  /* USERTrust ECC Certification Authority */
  {384,"1aac545aa9f96823e77ad5246f53c65ad84babc6d5b6d1e67371aedd9cd60c61fddba08903b80514ec57ceee5d3fe221",
       "b3cef7d48a79e0a3837e2d97d061c4f199dc259163ab7f30a3b470e2c7a1339cf3bf2e5c53b15fb37d327f8a34e37979"},
};
#define X509_NTRUST ((int)(sizeof(TRUST)/sizeof(TRUST[0])))

static uint32_t x509_hex(const char *h, uint8_t *out) {
    uint32_t n = 0;
    for (; h[0] && h[1]; h += 2) {
        int hi = (h[0]<='9')?h[0]-'0':(h[0]|32)-'a'+10;
        int lo = (h[1]<='9')?h[1]-'0':(h[1]|32)-'a'+10;
        out[n++] = (uint8_t)((hi<<4)|lo);
    }
    return n;
}

/* hash msg per hashbits (256/384/512) then ECDSA-verify with (curve,qx,qy). */
static int x509_ecdsa(const ec_curve *p256, const ec_curve *p384, int curve,
                      const uint8_t *qx, const uint8_t *qy, int hashbits,
                      const uint8_t *msg, uint32_t mlen,
                      const uint8_t *r, uint32_t rlen, const uint8_t *s, uint32_t slen) {
    uint8_t h[64]; uint32_t hl;
    if (hashbits == 256) { sha256(msg, mlen, h); hl = 32; }
    else if (hashbits == 384) { sha384(msg, mlen, h); hl = 48; }
    else if (hashbits == 512) { sha512(msg, mlen, h); hl = 64; }
    else return 0;                                    /* unsupported hash -> fail closed */
    const ec_curve *cv = (curve == 384) ? p384 : p256;
    return ecdsa_verify(cv, qx, qy, h, hl, r, rlen, s, slen);
}

static int ci_eq(const char *a, const uint8_t *b, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        char x = a[i]; if (x >= 'A' && x <= 'Z') x += 32;
        char y = (char)b[i]; if (y >= 'A' && y <= 'Z') y += 32;
        if (x != y || a[i] == 0) return 0;
    }
    return a[n] == 0;
}

/* leaf SAN dNSName match (exact + leftmost-label wildcard, RFC 6125). */
static int x509_host_match(const x509_cert *leaf, const char *host) {
    if (!leaf->san) return 0;
    der d = {leaf->san, leaf->san + leaf->san_len}; uint8_t t; const uint8_t *v; uint32_t l;
    while (der_tlv(&d, &t, &v, &l) == 0) {
        if (t != 0x82) continue;                       /* dNSName = [2] IA5String */
        if (v[0] == '*' && l >= 2 && v[1] == '.') {     /* wildcard: one label */
            const char *dot = host; while (*dot && *dot != '.') dot++;
            if (*dot != '.' || dot == host) continue;   /* host needs >=1 label + dot */
            if (ci_eq(dot + 1, v + 2, l - 2)) return 1;
        } else if (ci_eq(host, v, l)) return 1;
    }
    return 0;
}

/* Does this cert's signature verify under any pinned trust anchor? */
static int x509_rooted(const ec_curve *p256, const ec_curve *p384, const x509_cert *cert) {
    for (int k = 0; k < X509_NTRUST; k++) {
        uint8_t rx[48], ry[48]; x509_hex(TRUST[k].qx_hex, rx); x509_hex(TRUST[k].qy_hex, ry);
        if (x509_ecdsa(p256, p384, TRUST[k].curve, rx, ry,
                       cert->sig_hash, cert->tbs, cert->tbs_len,
                       cert->r, cert->rlen, cert->s, cert->slen)) return 1;
    }
    return 0;
}

/* Full chain validation. certs[0]=leaf..certs[n-1]=top (as sent, root NOT included).
 * now = current time as YYYYMMDDHHMMSS. On success returns 0 and fills leaf_out
 * (its pubkey is then used by tls.h to check CertificateVerify). Any failure < 0.
 *
 * Walks upward from the leaf, and terminates at the FIRST cert signed by a pinned
 * root — so servers that append cross-signed / redundant trailing certs (e.g. a root
 * re-signed by an older RSA CA, which this ECDSA-only parser can't read) are handled:
 * those extras are never parsed once a pinned anchor is reached. */
static int x509_validate(const uint8_t **certs, const uint32_t *lens, int n,
                         const char *host, uint64_t now, x509_cert *leaf_out) {
    if (n < 1 || n > X509_MAX_CERTS) return -1;
    ec_curve p256, p384; ec_p256(&p256); ec_p384(&p384);
    x509_cert leaf, cur;
    if (x509_parse(certs[0], lens[0], 1, &leaf)) return -2;     /* leaf: +validity +SAN */
    cur = leaf;

    int rooted = 0;
    for (int i = 0; i < n; i++) {
        if (x509_rooted(&p256, &p384, &cur)) { rooted = 1; break; }   /* chain terminates here */
        if (i + 1 >= n) break;                                        /* no issuer left */
        x509_cert issuer;
        if (x509_parse(certs[i+1], lens[i+1], 0, &issuer)) return -2;
        if (!x509_ecdsa(&p256, &p384, issuer.curve, issuer.qx, issuer.qy,
                        cur.sig_hash, cur.tbs, cur.tbs_len,
                        cur.r, cur.rlen, cur.s, cur.slen)) return -3;  /* bad link */
        cur = issuer;
    }
    if (!rooted) return -4;

    if (!x509_host_match(&leaf, host)) return -5;
    if (now == 0 || now < leaf.not_before || now > leaf.not_after) return -6;
    *leaf_out = leaf;
    return 0;
}
#endif /* SUTRA_TLS_X509_H */
