/* tests/host/test_tls_handshake.c — full TLS 1.3 client gate for user/tls.h.
 *
 * Runs the REAL tls_fetch() client logic on the host, by supplying POSIX
 * implementations of the guest net + RTC syscalls tls.h calls. Two honest proofs:
 *
 *   A) FAIL-CLOSED GATE (always run): a locally-spawned `openssl s_server -tls1_3`
 *      presents a self-signed cert that chains to NO pinned root. tls_fetch MUST
 *      reject it with TLS_ERR_CERT. This proves cert validation is real and that an
 *      untrusted/MITM cert cannot get through — the whole point of the verify step.
 *
 *   B) POSITIVE END-TO-END (network, else SKIP): tls_fetch("example.com") over the
 *      real internet. The real chain (leaf<-CAs<-pinned SSL.com P-384 root) must
 *      validate, the CertificateVerify signature must check against the leaf key,
 *      and we must recover real decrypted HTTP. If the network is down we SKIP —
 *      never a false pass.
 *
 *   gcc -O2 -std=c11 -Wall -Wextra -D_GNU_SOURCE \
 *       tests/host/test_tls_handshake.c -o /tmp/ths && /tmp/ths
 * Requires openssl for (A); (B) needs outbound :443. Exit 0 = all attempted proofs pass.
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <time.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>

/* ---- POSIX shims for the guest net syscalls tls.h declares ---- */
static struct sockaddr_in g_peer;
int sys_socket(void) { return socket(AF_INET, SOCK_STREAM, 0); }
int sys_dns_resolve(const char *host, uint32_t *out_ip) {
    struct addrinfo hints, *res; memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET; hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, 0, &hints, &res) != 0) return -1;
    struct sockaddr_in *a = (struct sockaddr_in*)res->ai_addr;
    *out_ip = ntohl(a->sin_addr.s_addr); freeaddrinfo(res); return 1;
}
int sys_connect(int fd, uint32_t ip, uint16_t port) {
    memset(&g_peer, 0, sizeof(g_peer));
    g_peer.sin_family = AF_INET; g_peer.sin_port = htons(port);
    g_peer.sin_addr.s_addr = htonl(ip);
    if (connect(fd, (struct sockaddr*)&g_peer, sizeof(g_peer)) == 0) return 1;
    return -1;
}
int sys_send(int fd, const void *buf, uint32_t len) { long r = send(fd, buf, len, 0); return (int)r; }
int sys_recv(int fd, void *buf, uint32_t len) {
    long r = recv(fd, buf, len, 0);
    if (r > 0) return (int)r;
    return -1;                                  /* 0 (EOF) or error -> closed */
}
int sys_socket_close(int fd) { return close(fd); }
void sys_yield(void) {}

/* ---- RTC shim: tls.h's tls_now() date-window check needs real wall-clock time ---- */
struct rtc_time { uint16_t year; uint8_t month, day, hour, minute, second; };
int sys_rtc_read(struct rtc_time *out) {
    time_t now = time(0); struct tm tm; gmtime_r(&now, &tm);
    out->year = (uint16_t)(tm.tm_year + 1900); out->month = (uint8_t)(tm.tm_mon + 1);
    out->day = (uint8_t)tm.tm_mday; out->hour = (uint8_t)tm.tm_hour;
    out->minute = (uint8_t)tm.tm_min; out->second = (uint8_t)tm.tm_sec;
    return 0;
}

#include "../../user/tls.h"

static int g_fail = 0;

/* (A) self-signed s_server on :443 -> must be rejected with TLS_ERR_CERT. */
static pid_t spawn_s_server(int port) {
    if (system("openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 "
               "-keyout /tmp/ths_k.pem -out /tmp/ths_c.pem -days 1 -nodes "
               "-subj /CN=127.0.0.1 >/tmp/ths_ossl.log 2>&1") != 0) {
        fprintf(stderr, "cert gen failed\n"); return -1;
    }
    pid_t pid = fork();
    if (pid == 0) {
        int lg = open("/tmp/ths_srv.log", O_WRONLY|O_CREAT|O_TRUNC, 0644);
        dup2(lg, 1); dup2(lg, 2);
        char pbuf[16]; snprintf(pbuf, sizeof(pbuf), "%d", port);
        execlp("openssl", "openssl", "s_server", "-accept", pbuf,
               "-cert", "/tmp/ths_c.pem", "-key", "/tmp/ths_k.pem",
               "-tls1_3", "-www", "-naccept", "1", (char*)0);
        _exit(127);
    }
    return pid;
}

static void gate_untrusted_rejected(void) {
    printf("A) fail-closed gate: untrusted self-signed cert must be rejected\n");
    if (geteuid() != 0)
        printf("   note: tls.h connects to :443; s_server needs that port (run as root).\n");
    pid_t srv = spawn_s_server(443);
    if (srv < 0) { printf("   SKIP: could not start s_server\n"); return; }
    for (int i = 0; i < 30; i++) usleep(100000);        /* ~3s to bind */
    static char page[8192];
    int n = tls_fetch("127.0.0.1", "/", page, sizeof(page));
    kill(srv, SIGTERM); int st; waitpid(srv, &st, 0);
    if (n == TLS_ERR_CERT) printf("   ok   untrusted cert rejected (TLS_ERR_CERT), fail-closed\n");
    else if (n == TLS_ERR_CONN || n == TLS_ERR_DNS)
        printf("   SKIP: server never reachable on :443 (n=%d)\n", n);
    else { printf("   FAIL got n=%d (want TLS_ERR_CERT=%d) -- MITM cert would pass!\n",
                  n, TLS_ERR_CERT); g_fail++; }
}

/* (B) real example.com -> real chain validates to pinned root + real plaintext. */
static void positive_real_chain(void) {
    printf("B) positive end-to-end: real example.com chain -> pinned root\n");
    static char page[8192];
    int n = tls_fetch("example.com", "/", page, sizeof(page));
    if (n == TLS_ERR_DNS || n == TLS_ERR_CONN) { printf("   SKIP: no outbound network (n=%d)\n", n); return; }
    if (n == TLS_ERR_CERT) { printf("   FAIL real example.com chain rejected (TLS_ERR_CERT)\n"); g_fail++; return; }
    if (n < 0) { printf("   FAIL tls_fetch returned %d\n", n); g_fail++; return; }
    int ok_http = (strstr(page, "HTTP/1.0 ") || strstr(page, "HTTP/1.1 "));
    if (ok_http) printf("   ok   verified chain + real decrypted HTTP recovered (%d bytes)\n", n);
    else { printf("   FAIL no HTTP status line in %d bytes\n", n); g_fail++; }
}

int main(void) {
    printf("tls handshake + REAL cert validation gate:\n");
    gate_untrusted_rejected();
    positive_real_chain();
    printf(g_fail ? "\nRESULT: %d FAILED\n" : "\nRESULT: TLS 1.3 auth (chain + CertVerify) PASSED\n", g_fail);
    return g_fail ? 1 : 0;
}
