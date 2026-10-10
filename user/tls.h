/* user/tls.h — a minimal but REAL TLS 1.3 client for SUTRA's terminals.
 *
 * RFC 8446. One ciphersuite: TLS_CHACHA20_POLY1305_SHA256 (0x1303), one key
 * exchange group: x25519 (0x001d). All primitives come from tls_crypto.h, each
 * proven against its published vector in tests/host/test_tls_crypto.c. This file
 * is the wire protocol: ClientHello, the key schedule, record protection, reading
 * the server's encrypted flight, verifying the server Finished, sending our
 * Finished, then GET/response over the application keys.
 *
 * SCOPE — fully authenticated TLS 1.3. The handshake is real, the traffic is
 * encrypted + authenticated by the AEAD, we verify the server Finished (proves the
 * key agreement), AND we authenticate the server against impersonation: the
 * certificate chain is validated to a pinned trust anchor and the CertificateVerify
 * signature is checked with the leaf key (tls_x509.h / tls_ec.h, ECDSA P-256/P-384).
 * Any failure is fail-closed (TLS_ERR_CERT) and surfaced in the UI, never hidden.
 * ponytail: entropy below is rdtsc/RDRAND, not a kernel CSPRNG — upgrade when one exists.
 *
 * The includer must provide `struct rtc_time` + `int sys_rtc_read(struct rtc_time*)`
 * (for tls_now(), the date-window check) and `sys_yield` — the guest gets them from
 * init.c/gui.h, the host test from its shims.
 */
#ifndef SUTRA_TLS_H
#define SUTRA_TLS_H
#include <stdint.h>
#include "tls_crypto.h"
#include "tls_x509.h"     /* ECDSA cert-chain validation (pulls tls_ec.h) */

/* Net syscalls (declared in init.c, defined in sutra.c). sys_yield is provided by
 * the includer (gui.h in the guest, the host test's shim) — declaring it here too
 * would clash with gui.h's `static inline` definition, so we don't. */
int sys_socket(void);
int sys_connect(int fd, uint32_t ip, uint16_t port);
int sys_send(int fd, const void *buf, uint32_t len);
int sys_recv(int fd, void *buf, uint32_t len);
int sys_dns_resolve(const char *hostname, uint32_t *out_ip);
int sys_socket_close(int fd);

#define TLS_OK            0
#define TLS_ERR_DNS     (-102)   /* mirror FETCH_ERR_* so callers map 1:1 */
#define TLS_ERR_CONN    (-103)
#define TLS_ERR_SEND    (-104)
#define TLS_ERR_RECV    (-105)
#define TLS_ERR_PROTO   (-110)   /* malformed / unexpected handshake        */
#define TLS_ERR_ALERT   (-111)   /* server sent a fatal alert               */
#define TLS_ERR_FIN     (-112)   /* server Finished verify_data mismatch    */
#define TLS_ERR_CERT    (-113)   /* cert chain / CertificateVerify invalid  */

#define TLS_REC_MAX   18432      /* 16384 max fragment + header + AEAD slack */
#define TLS_SPIN      2000000

/* ---- entropy (best available; honest ceiling noted in the file header) ---- */
static inline uint64_t tls_rdtsc(void) {
    uint32_t lo, hi; __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi)); return ((uint64_t)hi<<32)|lo;
}
static int tls_rdrand64(uint64_t *out) {
    uint32_t a, b, c, d;
    __asm__ __volatile__("cpuid" : "=a"(a),"=b"(b),"=c"(c),"=d"(d) : "a"(1U),"c"(0U));
    if (!(c & (1u<<30))) return 0;                          /* CPUID.01H:ECX.RDRAND */
    for (int t = 0; t < 16; t++) {
        uint64_t v; uint8_t ok;
        __asm__ __volatile__("rdrand %0; setc %1" : "=r"(v),"=qm"(ok));
        if (ok) { *out = v; return 1; }
    }
    return 0;
}
static void tls_random(uint8_t *out, uint32_t n) {
    uint32_t got = 0;
    while (got < n) {
        uint64_t r;
        if (tls_rdrand64(&r)) { for (int i = 0; i < 8 && got < n; i++) out[got++] = (uint8_t)(r>>(8*i)); continue; }
        uint64_t s[4];                                      /* fallback: hash rdtsc jitter */
        for (int i = 0; i < 4; i++) { s[i] = tls_rdtsc(); for (volatile int k = 0; k < 131; k++) {} }
        s[0] ^= (uint64_t)(uintptr_t)(out + got);
        uint8_t blk[32]; sha256(s, sizeof(s), blk);
        for (int i = 0; i < 32 && got < n; i++) out[got++] = blk[i];
    }
}

typedef struct {
    int fd;
    sha256_ctx tr;                     /* running transcript hash (handshake msgs) */
    uint8_t rkey[32], riv[12]; uint64_t rseq;   /* read (server) protection  */
    uint8_t wkey[32], wiv[12]; uint64_t wseq;   /* write (client) protection */
    int encrypted;                     /* 0 = plaintext records, 1 = protected  */
} tls_conn;

/* Read exactly n bytes from the socket (blocking with a spin bound). */
static int tls_read_n(int fd, uint8_t *buf, uint32_t n) {
    uint32_t got = 0; long spin = TLS_SPIN;
    while (got < n) {
        int r = sys_recv(fd, buf+got, n-got);
        if (r > 0) { got += r; spin = TLS_SPIN; continue; }
        if (r < 0) return TLS_ERR_RECV;                     /* closed */
        if (--spin <= 0) return TLS_ERR_RECV;
        sys_yield();
    }
    return (int)got;
}
static int tls_write_all(int fd, const uint8_t *buf, uint32_t n) {
    uint32_t sent = 0; long spin = TLS_SPIN;
    while (sent < n) {
        int r = sys_send(fd, buf+sent, n-sent);
        if (r > 0) { sent += r; spin = TLS_SPIN; continue; }
        if (r < 0) return TLS_ERR_SEND;
        if (--spin <= 0) return TLS_ERR_SEND;
        sys_yield();
    }
    return TLS_OK;
}

/* ---- record layer ---- */
static uint8_t g_tls_rec[TLS_REC_MAX + 5];   /* one live record (single-threaded) */
static uint8_t g_tls_inner[TLS_REC_MAX];

static void tls_nonce(const uint8_t iv[12], uint64_t seq, uint8_t out[12]) {
    for (int i = 0; i < 12; i++) out[i] = iv[i];
    for (int i = 0; i < 8; i++) out[11-i] ^= (uint8_t)(seq >> (8*i));   /* big-endian seq */
}
/* Read one record. On success *ctype = (inner) content type, out[0..*plen). */
static int tls_recv_record(tls_conn *c, uint8_t *ctype, uint8_t *out, uint32_t *plen) {
    for (;;) {
        uint8_t hdr[5];
        int r = tls_read_n(c->fd, hdr, 5); if (r < 0) return r;
        uint32_t len = ((uint32_t)hdr[3]<<8) | hdr[4];
        if (len > TLS_REC_MAX) return TLS_ERR_PROTO;
        r = tls_read_n(c->fd, g_tls_rec, len); if (r < 0) return r;
        if (hdr[0] == 20) continue;                          /* change_cipher_spec: ignore */
        if (!c->encrypted) {
            if (hdr[0] == 21) return TLS_ERR_ALERT;
            *ctype = hdr[0];
            for (uint32_t i = 0; i < len; i++) out[i] = g_tls_rec[i];
            *plen = len; return TLS_OK;
        }
        if (len < 17) return TLS_ERR_PROTO;
        uint8_t nonce[12]; tls_nonce(c->riv, c->rseq, nonce);
        uint32_t ctlen = len - 16;
        if (aead_open(c->rkey, nonce, hdr, 5, g_tls_rec, ctlen, g_tls_rec + ctlen, out) != 0)
            return TLS_ERR_PROTO;
        c->rseq++;
        uint32_t p = ctlen; while (p > 0 && out[p-1] == 0) p--;  /* strip padding */
        if (p == 0) return TLS_ERR_PROTO;
        *ctype = out[p-1]; *plen = p - 1;
        if (out[p-1] == 21) return TLS_ERR_ALERT;
        return TLS_OK;
    }
}
static int tls_send_plain(tls_conn *c, uint8_t ctype, const uint8_t *data, uint32_t len) {
    g_tls_rec[0]=ctype; g_tls_rec[1]=0x03; g_tls_rec[2]=0x03;
    g_tls_rec[3]=(uint8_t)(len>>8); g_tls_rec[4]=(uint8_t)len;
    for (uint32_t i = 0; i < len; i++) g_tls_rec[5+i] = data[i];
    return tls_write_all(c->fd, g_tls_rec, len + 5);
}
static int tls_send_encrypted(tls_conn *c, uint8_t inner_type, const uint8_t *data, uint32_t len) {
    uint32_t innerlen = len + 1, ctlen = innerlen + 16;      /* data||type, +tag; no padding */
    g_tls_rec[0]=23; g_tls_rec[1]=0x03; g_tls_rec[2]=0x03;
    g_tls_rec[3]=(uint8_t)(ctlen>>8); g_tls_rec[4]=(uint8_t)ctlen;
    for (uint32_t i = 0; i < len; i++) g_tls_inner[i] = data[i];
    g_tls_inner[len] = inner_type;
    uint8_t nonce[12]; tls_nonce(c->wiv, c->wseq, nonce);
    aead_seal(c->wkey, nonce, g_tls_rec, 5, g_tls_inner, innerlen, g_tls_rec+5, g_tls_rec+5+innerlen);
    c->wseq++;
    return tls_write_all(c->fd, g_tls_rec, ctlen + 5);
}

/* ---- key schedule (RFC 8446 §7.1) ---- */
static void tls_derive_keys(const uint8_t secret[32], uint8_t key[32], uint8_t iv[12]) {
    tls13_expand_label(secret, "key", 0, 0, key, 32);
    tls13_expand_label(secret, "iv",  0, 0, iv,  12);
}
static void tls_finished_mac(const uint8_t traffic_secret[32], const uint8_t transcript[32], uint8_t out[32]) {
    uint8_t fk[32];
    tls13_expand_label(traffic_secret, "finished", 0, 0, fk, 32);
    hmac_sha256(fk, 32, transcript, 32, out);
}

/* Append a handshake message (its 4-byte header is part of `msg`) to the running
 * transcript hash. We keep a copy of the ctx so we can finalize at several points. */
static void tls_transcript_snapshot(const sha256_ctx *tr, uint8_t out[32]) {
    sha256_ctx tmp = *tr; sha256_final(&tmp, out);
}

/* Build the full ClientHello handshake message (incl. its 4-byte header) into
 * out[]; returns the total length. One suite (0x1303), one group (x25519). */
static uint32_t tls_build_client_hello(const uint8_t pub[32], const uint8_t crand[32],
                                       const char *host, uint8_t *out) {
    uint32_t i = 4;                                          /* leave room for HS header */
    out[i++]=0x03; out[i++]=0x03;                            /* legacy_version = TLS1.2 */
    for (int k = 0; k < 32; k++) out[i++] = crand[k];        /* random */
    out[i++]=32; for (int k = 0; k < 32; k++) out[i++] = crand[k];  /* legacy_session_id */
    out[i++]=0x00; out[i++]=0x02; out[i++]=0x13; out[i++]=0x03;     /* cipher: CHACHA20 */
    out[i++]=0x01; out[i++]=0x00;                            /* compression: null */
    uint32_t ext_len_pos = i; i += 2;                        /* extensions length (fill later) */
    uint32_t ext_start = i;
    /* supported_versions -> TLS 1.3 */
    out[i++]=0x00; out[i++]=0x2b; out[i++]=0x00; out[i++]=0x03; out[i++]=0x02; out[i++]=0x03; out[i++]=0x04;
    /* supported_groups -> x25519 */
    out[i++]=0x00; out[i++]=0x0a; out[i++]=0x00; out[i++]=0x04; out[i++]=0x00; out[i++]=0x02; out[i++]=0x00; out[i++]=0x1d;
    /* signature_algorithms (required ext; we don't verify certs yet, but must offer) */
    static const uint8_t sa[] = {0x04,0x03, 0x08,0x04, 0x04,0x01, 0x08,0x07,
                                 0x08,0x05, 0x05,0x01, 0x08,0x06, 0x06,0x01};
    uint32_t sn = (uint32_t)sizeof(sa);
    out[i++]=0x00; out[i++]=0x0d;
    out[i++]=(uint8_t)((sn+2)>>8); out[i++]=(uint8_t)(sn+2);
    out[i++]=(uint8_t)(sn>>8); out[i++]=(uint8_t)sn;
    for (uint32_t k = 0; k < sn; k++) out[i++] = sa[k];
    /* key_share -> x25519 public key */
    out[i++]=0x00; out[i++]=0x33; out[i++]=0x00; out[i++]=0x26;
    out[i++]=0x00; out[i++]=0x24; out[i++]=0x00; out[i++]=0x1d; out[i++]=0x00; out[i++]=0x20;
    for (int k = 0; k < 32; k++) out[i++] = pub[k];
    /* server_name (SNI) */
    uint32_t hl = 0; while (host[hl]) hl++;
    uint32_t sni_list = hl + 3, ext_data = sni_list + 2;
    out[i++]=0x00; out[i++]=0x00;
    out[i++]=(uint8_t)(ext_data>>8); out[i++]=(uint8_t)ext_data;
    out[i++]=(uint8_t)(sni_list>>8); out[i++]=(uint8_t)sni_list;
    out[i++]=0x00; out[i++]=(uint8_t)(hl>>8); out[i++]=(uint8_t)hl;
    for (uint32_t k = 0; k < hl; k++) out[i++] = (uint8_t)host[k];
    uint32_t ext_len = i - ext_start;
    out[ext_len_pos]=(uint8_t)(ext_len>>8); out[ext_len_pos+1]=(uint8_t)ext_len;
    uint32_t body = i - 4;
    out[0]=0x01; out[1]=(uint8_t)(body>>16); out[2]=(uint8_t)(body>>8); out[3]=(uint8_t)body;
    return i;
}

/* ---- handshake driver ---- */
static uint8_t g_tls_dec[TLS_REC_MAX];      /* one decrypted record */
static uint8_t g_hs[20480];                 /* reassembled handshake-message stream */
static uint32_t g_hs_len, g_hs_off;

/* Extract the server's x25519 public key from a ServerHello body. */
static int tls_parse_server_hello(const uint8_t *b, uint32_t n, uint8_t server_pub[32]) {
    uint32_t i = 2 + 32;                                    /* legacy_version + random */
    if (i >= n) return TLS_ERR_PROTO;
    uint32_t sid = b[i++]; i += sid;                        /* session_id echo */
    if (i + 3 > n) return TLS_ERR_PROTO;
    if (b[i] != 0x13 || b[i+1] != 0x03) return TLS_ERR_PROTO; /* must pick our suite */
    i += 2; i += 1;                                         /* compression method */
    if (i + 2 > n) return TLS_ERR_PROTO;
    uint32_t ext_len = ((uint32_t)b[i]<<8)|b[i+1]; i += 2;
    uint32_t end = i + ext_len; if (end > n) return TLS_ERR_PROTO;
    while (i + 4 <= end) {
        uint32_t et = ((uint32_t)b[i]<<8)|b[i+1];
        uint32_t el = ((uint32_t)b[i+2]<<8)|b[i+3]; i += 4;
        if (i + el > end) return TLS_ERR_PROTO;
        if (et == 0x0033) {                                 /* key_share */
            if (el < 4) return TLS_ERR_PROTO;
            uint32_t grp = ((uint32_t)b[i]<<8)|b[i+1];
            uint32_t kl  = ((uint32_t)b[i+2]<<8)|b[i+3];
            if (grp != 0x001d || kl != 32 || el < 4 + 32) return TLS_ERR_PROTO;
            for (int k = 0; k < 32; k++) server_pub[k] = b[i+4+k];
            return TLS_OK;
        }
        i += el;
    }
    return TLS_ERR_PROTO;                                   /* no x25519 key_share */
}
static int tls_hs_fill(tls_conn *c) {
    if (g_hs_off > 0) {                                     /* compact consumed prefix */
        for (uint32_t i = g_hs_off; i < g_hs_len; i++) g_hs[i-g_hs_off] = g_hs[i];
        g_hs_len -= g_hs_off; g_hs_off = 0;
    }
    uint8_t ct; uint32_t pl;
    int r = tls_recv_record(c, &ct, g_tls_dec, &pl); if (r < 0) return r;
    if (ct != 22) return TLS_ERR_PROTO;                    /* expect handshake content */
    if (g_hs_len + pl > sizeof(g_hs)) return TLS_ERR_PROTO;
    for (uint32_t i = 0; i < pl; i++) g_hs[g_hs_len++] = g_tls_dec[i];
    return TLS_OK;
}
/* Yield the next complete handshake message (header+body) from the stream. */
static int tls_hs_next(tls_conn *c, const uint8_t **msg, uint32_t *mlen) {
    for (;;) {
        if (g_hs_len - g_hs_off >= 4) {
            uint32_t l = ((uint32_t)g_hs[g_hs_off+1]<<16)|((uint32_t)g_hs[g_hs_off+2]<<8)|g_hs[g_hs_off+3];
            if (g_hs_len - g_hs_off >= 4 + l) { *msg = &g_hs[g_hs_off]; *mlen = 4 + l; g_hs_off += 4 + l; return TLS_OK; }
        }
        int r = tls_hs_fill(c); if (r < 0) return r;
    }
}

/* Full TLS 1.3 GET. Fills out[] with the decrypted HTTP response (headers + body,
 * NUL-terminated); returns byte count or a TLS_ERR_*. Confidential + Finished-
 * verified; certificate chain NOT yet validated (see file header). */
static uint8_t g_ch[2048];
static uint8_t g_cert[8192];        /* copy of the Certificate message (survives reassembly) */
static uint8_t g_cv[600];           /* copy of the CertificateVerify signature bytes */

/* current time as YYYYMMDDHHMMSS from the RTC (0 if unavailable -> date check fails) */
static uint64_t tls_now(void) {
    struct rtc_time t;
    if (sys_rtc_read(&t) != 0) return 0;
    uint64_t r = t.year;
    r = r*100 + t.month; r = r*100 + t.day;
    r = r*100 + t.hour;  r = r*100 + t.minute; r = r*100 + t.second;
    return r;
}
int tls_fetch(const char *host, const char *path, char *out, int out_cap) {
    static const uint8_t Z32[32] = {0};
    g_hs_len = 0; g_hs_off = 0;
    tls_conn c; c.encrypted = 0; c.rseq = 0; c.wseq = 0; sha256_init(&c.tr);

    uint32_t ip; long spin = TLS_SPIN;
    for (;;) { int r = sys_dns_resolve(host, &ip); if (r==1) break; if (r<0||--spin<=0) return TLS_ERR_DNS; sys_yield(); }
    c.fd = sys_socket(); if (c.fd < 0) return TLS_ERR_CONN;
    spin = TLS_SPIN;
    for (;;) { int r = sys_connect(c.fd, ip, 443); if (r==1) break; if (r<0||--spin<=0) { sys_socket_close(c.fd); return TLS_ERR_CONN; } sys_yield(); }

    uint8_t priv[32], pub[32], crand[32];
    tls_random(priv, 32); x25519_base(pub, priv); tls_random(crand, 32);

    uint32_t chlen = tls_build_client_hello(pub, crand, host, g_ch);
    sha256_update(&c.tr, g_ch, chlen);
    int r = tls_send_plain(&c, 22, g_ch, chlen); if (r < 0) { sys_socket_close(c.fd); return r; }

    uint8_t ctype; uint32_t plen;
    r = tls_recv_record(&c, &ctype, g_tls_dec, &plen); if (r < 0) { sys_socket_close(c.fd); return r; }
    if (ctype != 22 || plen < 4 || g_tls_dec[0] != 2) { sys_socket_close(c.fd); return TLS_ERR_PROTO; }
    uint32_t shlen = 4 + (((uint32_t)g_tls_dec[1]<<16)|((uint32_t)g_tls_dec[2]<<8)|g_tls_dec[3]);
    if (shlen > plen) { sys_socket_close(c.fd); return TLS_ERR_PROTO; }
    sha256_update(&c.tr, g_tls_dec, shlen);
    uint8_t spub[32];
    r = tls_parse_server_hello(g_tls_dec + 4, shlen - 4, spub); if (r < 0) { sys_socket_close(c.fd); return r; }

    /* key schedule up to handshake traffic secrets */
    uint8_t ecdhe[32]; x25519(ecdhe, priv, spub);
    uint8_t th_sh[32]; tls_transcript_snapshot(&c.tr, th_sh);
    uint8_t early[32]; hkdf_extract(Z32, 32, Z32, 32, early);
    uint8_t derived[32]; tls13_derive_secret(early, "derived", (const uint8_t*)"", 0, derived);
    uint8_t hs[32]; hkdf_extract(derived, 32, ecdhe, 32, hs);
    uint8_t chts[32], shts[32];
    tls13_expand_label(hs, "c hs traffic", th_sh, 32, chts, 32);
    tls13_expand_label(hs, "s hs traffic", th_sh, 32, shts, 32);
    tls_derive_keys(shts, c.rkey, c.riv); c.rseq = 0;
    tls_derive_keys(chts, c.wkey, c.wiv); c.wseq = 0;
    c.encrypted = 1;

    /* read the server's encrypted flight: EncryptedExtensions, Certificate,
     * CertificateVerify, Finished. Hash each into the transcript; capture the
     * Certificate + CertificateVerify (and the transcript snapshot right after
     * Certificate) so we can authenticate the chain once the flight is in. */
    const uint8_t *msg; uint32_t mlen;
    const uint8_t *certs[X509_MAX_CERTS]; uint32_t clens[X509_MAX_CERTS]; int ncerts = 0;
    uint8_t th_cert[32]; int have_cert = 0;
    uint16_t cv_scheme = 0; uint32_t cv_siglen = 0;
    for (;;) {
        r = tls_hs_next(&c, &msg, &mlen); if (r < 0) { sys_socket_close(c.fd); return r; }
        if (msg[0] == 20) {                                  /* Finished */
            if (mlen != 4 + 32) { sys_socket_close(c.fd); return TLS_ERR_PROTO; }
            uint8_t th_bf[32]; tls_transcript_snapshot(&c.tr, th_bf);
            uint8_t exp[32]; tls_finished_mac(shts, th_bf, exp);
            uint8_t diff = 0; for (int i = 0; i < 32; i++) diff |= exp[i] ^ msg[4+i];
            if (diff) { sys_socket_close(c.fd); return TLS_ERR_FIN; }
            sha256_update(&c.tr, msg, mlen);                 /* now include it */
            break;
        }
        if (msg[0] == 0x0b) {                                /* Certificate */
            if (mlen > sizeof(g_cert)) { sys_socket_close(c.fd); return TLS_ERR_PROTO; }
            for (uint32_t i = 0; i < mlen; i++) g_cert[i] = msg[i];  /* copy: survives reassembly */
            /* body: 1-byte ctx len, 3-byte list len, then {3-byte cert len, cert, 2-byte ext} */
            uint32_t o = 4; uint32_t ctxl = g_cert[o]; o += 1 + ctxl;
            if (o + 3 > mlen) { sys_socket_close(c.fd); return TLS_ERR_PROTO; }
            uint32_t listlen = ((uint32_t)g_cert[o]<<16)|((uint32_t)g_cert[o+1]<<8)|g_cert[o+2]; o += 3;
            uint32_t lend = o + listlen; if (lend > mlen) { sys_socket_close(c.fd); return TLS_ERR_PROTO; }
            while (o + 3 <= lend && ncerts < X509_MAX_CERTS) {
                uint32_t cl = ((uint32_t)g_cert[o]<<16)|((uint32_t)g_cert[o+1]<<8)|g_cert[o+2]; o += 3;
                if (o + cl > lend) { sys_socket_close(c.fd); return TLS_ERR_PROTO; }
                certs[ncerts] = &g_cert[o]; clens[ncerts] = cl; ncerts++; o += cl;
                if (o + 2 > lend) break;
                uint32_t extl = ((uint32_t)g_cert[o]<<8)|g_cert[o+1]; o += 2 + extl;   /* skip exts */
            }
            sha256_update(&c.tr, msg, mlen);
            tls_transcript_snapshot(&c.tr, th_cert); have_cert = 1;  /* CH..Certificate */
            continue;
        }
        if (msg[0] == 0x0f) {                                /* CertificateVerify */
            if (mlen < 8) { sys_socket_close(c.fd); return TLS_ERR_PROTO; }
            cv_scheme = ((uint16_t)msg[4]<<8)|msg[5];
            cv_siglen = ((uint32_t)msg[6]<<8)|msg[7];
            if (cv_siglen > sizeof(g_cv) || 8 + cv_siglen > mlen) { sys_socket_close(c.fd); return TLS_ERR_PROTO; }
            for (uint32_t i = 0; i < cv_siglen; i++) g_cv[i] = msg[8+i];
            sha256_update(&c.tr, msg, mlen);
            continue;
        }
        sha256_update(&c.tr, msg, mlen);                     /* EncryptedExtensions */
    }

    /* ---- authenticate the server: chain -> pinned root, then CertificateVerify ---- */
    if (!have_cert || ncerts < 1 || cv_scheme == 0) { sys_socket_close(c.fd); return TLS_ERR_CERT; }
    x509_cert leaf;
    if (x509_validate(certs, clens, ncerts, host, tls_now(), &leaf) != 0) {
        sys_socket_close(c.fd); return TLS_ERR_CERT;
    }
    /* CertificateVerify: leaf signs 64*0x20 || context || 0x00 || Transcript-Hash(CH..Cert) */
    int cv_curve, cv_hash;
    if      (cv_scheme == 0x0403) { cv_curve = 256; cv_hash = 256; }   /* ecdsa_secp256r1_sha256 */
    else if (cv_scheme == 0x0503) { cv_curve = 384; cv_hash = 384; }   /* ecdsa_secp384r1_sha384 */
    else { sys_socket_close(c.fd); return TLS_ERR_CERT; }              /* unsupported -> fail closed */
    if (cv_curve != leaf.curve) { sys_socket_close(c.fd); return TLS_ERR_CERT; }
    uint8_t cvmsg[64 + 33 + 1 + 32]; uint32_t ci = 0;
    for (int i = 0; i < 64; i++) cvmsg[ci++] = 0x20;
    const char *ctx = "TLS 1.3, server CertificateVerify";
    for (const char *p = ctx; *p; p++) cvmsg[ci++] = (uint8_t)*p;
    cvmsg[ci++] = 0x00;
    for (int i = 0; i < 32; i++) cvmsg[ci++] = th_cert[i];
    /* the signature (g_cv) is a DER ECDSA-Sig-Value SEQUENCE{r,s}; parse via x509 helper */
    x509_cert sig; if (x509_sig_rs_der(g_cv, cv_siglen, &sig)) { sys_socket_close(c.fd); return TLS_ERR_CERT; }
    ec_curve p256, p384; ec_p256(&p256); ec_p384(&p384);
    if (!x509_ecdsa(&p256, &p384, cv_curve, leaf.qx, leaf.qy, cv_hash,
                    cvmsg, ci, sig.r, sig.rlen, sig.s, sig.slen)) {
        sys_socket_close(c.fd); return TLS_ERR_CERT;
    }

    /* master secret + application traffic secrets over CH..server Finished */
    uint8_t th_sf[32]; tls_transcript_snapshot(&c.tr, th_sf);
    uint8_t derived2[32]; tls13_derive_secret(hs, "derived", (const uint8_t*)"", 0, derived2);
    uint8_t master[32]; hkdf_extract(derived2, 32, Z32, 32, master);
    uint8_t cats[32], sats[32];
    tls13_expand_label(master, "c ap traffic", th_sf, 32, cats, 32);
    tls13_expand_label(master, "s ap traffic", th_sf, 32, sats, 32);

    /* client Finished (encrypted under the client handshake key) */
    uint8_t cfin[36]; cfin[0]=20; cfin[1]=0; cfin[2]=0; cfin[3]=32;
    tls_finished_mac(chts, th_sf, cfin + 4);
    r = tls_send_encrypted(&c, 22, cfin, 36); if (r < 0) { sys_socket_close(c.fd); return r; }

    /* switch to application keys */
    tls_derive_keys(cats, c.wkey, c.wiv); c.wseq = 0;
    tls_derive_keys(sats, c.rkey, c.riv); c.rseq = 0;

    /* send the GET, encrypted */
    static uint8_t req[640]; int n = 0;
    const char *g1 = "GET "; while (*g1) req[n++] = (uint8_t)*g1++;
    for (const char *cc = path; *cc && n < 400; cc++) req[n++] = (uint8_t)*cc;
    const char *h1 = " HTTP/1.1\r\nHost: "; for (const char *cc = h1; *cc; cc++) req[n++] = (uint8_t)*cc;
    for (const char *cc = host; *cc && n < 560; cc++) req[n++] = (uint8_t)*cc;
    const char *h2 = "\r\nConnection: close\r\n\r\n"; for (const char *cc = h2; *cc; cc++) req[n++] = (uint8_t)*cc;
    r = tls_send_encrypted(&c, 23, req, (uint32_t)n); if (r < 0) { sys_socket_close(c.fd); return r; }

    /* read the encrypted response */
    int total = 0;
    for (;;) {
        uint8_t ct2; uint32_t pl2;
        r = tls_recv_record(&c, &ct2, g_tls_dec, &pl2);
        if (r < 0) break;                                    /* alert / close / timeout */
        if (ct2 == 23) {
            for (uint32_t i = 0; i < pl2 && total < out_cap-1; i++) out[total++] = (char)g_tls_dec[i];
            if (total >= out_cap-1) break;
        }
        /* ct2 == 22 (NewSessionTicket etc.) -> ignore */
    }
    out[total] = 0; sys_socket_close(c.fd);
    return total > 0 ? total : TLS_ERR_RECV;
}
#endif /* SUTRA_TLS_H */
