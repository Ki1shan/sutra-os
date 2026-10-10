/*
 * user/web_fetch.c
 *
 * The network seam for the AI service's web.fetch tool. ai_exec.c calls the
 * extern `web_fetch_raw()`; this TU is its ONLY guest definition, and it is the
 * ONLY place in the ai_svc link that pulls in tls.h.
 *
 * Why its own translation unit: tls.h drags in tls_crypto.h, whose SHA-256
 * (sha256_ctx / sha256_init/update/final) collides name-for-name with the
 * DIFFERENT SHA-256 ai_exec.c already carries for the /AI_KEY.BIN HMAC. Two
 * incompatible SHA-256s cannot share a TU, so the TLS one lives here, walled off,
 * and ai_exec.c only sees `int web_fetch_raw(...)`. tls_fetch()'s own logic is the
 * proven, cert-authenticated client — this file adds nothing but the prerequisites
 * tls.h asks its includer for (struct rtc_time + sys_rtc_read for the cert date
 * window, and sys_yield for the non-blocking net loops).
 */
#include <stdint.h>

/* MUST match kernel/drivers/rtc.h field order (see init.c). */
struct rtc_time {
    uint16_t year;
    uint8_t  month;
    uint8_t  day;
    uint8_t  hour;
    uint8_t  minute;
    uint8_t  second;
};
static inline int sys_rtc_read(struct rtc_time *out) {
    int64_t ret;
    __asm__ volatile("int $0x80" : "=a"(ret) : "a"(41), "D"(out) : "memory");
    return (int)ret;
}
static inline void sys_yield(void) {
    __asm__ volatile("int $0x80" : : "a"(16) : "memory");
}

#include "tls.h"   /* declares the net syscalls (defined in sutra.c); defines tls_fetch */

/* The single network line ai_exec.c's web.fetch handler routes through. */
int web_fetch_raw(const char *host, const char *path, char *out, int cap)
{
    return tls_fetch(host, path, out, cap);
}
