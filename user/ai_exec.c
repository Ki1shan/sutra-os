/*
 * user/ai_exec.c — the REAL implementations of every tool the registry marks
 * implemented. Ring 3, freestanding, no libc.
 *
 * This is where an AI-originated action finally touches the operating system, and
 * it is the last place that could quietly lie about what happened. It does not:
 *
 *   - Every error is the kernel's real error, mapped (never invented) into the
 *     tool taxonomy. `vfs_to_ai()` below is the whole mapping, in one place.
 *   - fs.write VERIFIES by re-reading the file and comparing bytes. If the commit
 *     did not land, the tool reports AI_E_VERIFY, not success. Phase 7 §11 —
 *     "never claim an action succeeded unless the underlying layer confirms it" —
 *     is implemented here, not asserted in a comment.
 *   - system.screen refuses with a real AI_E_UNSUPPORTED when no framebuffer was
 *     mapped, rather than reporting an empty diff as if it had looked.
 *
 * Why raw `int 0x80` instead of the sutra.c tool_* wrappers for files:
 * tool_read_file() collapses every open failure to -1, which would force these
 * handlers to invent a reason (is it missing? denied? an I/O error?). The AI path
 * must report the real one, so the file syscalls are issued directly. Vision,
 * context and process handling DO reuse sutra.c — those wrappers lose nothing.
 *
 * The host test links tests/kernel/stub_ai_exec.c instead of this file: these
 * bodies are syscalls, so they are proven against the real kernel in QEMU
 * (tests/integration/v0.8_ai_service_test.py), which is the only honest place.
 */

#include <stdint.h>
#include "ai_ast.h"
#include "ai_tools.h"
#include "sutra.h"
#include "recycle_bin.h"
#include "sutra_pkg.h"

/* Syscall numbers (kernel/arch/x86_64/cpu/syscall.h) and VFS open flags
 * (kernel/fs/vfs.h). Duplicated as literals because ring 3 links no kernel
 * headers; the numbers are the stable ABI, and test_capability pins them. */
#define SC_FILE_OPEN   12u
#define SC_FILE_READ   13u
#define SC_FILE_WRITE  14u
#define SC_FILE_CLOSE  15u
#define SC_PROC_STAT   19u
#define SC_DIR_LIST    20u
#define SC_PROC_KILL   22u
#define SC_MKDIR       46u          /* SYS_MKDIR (syscall.h) — CAP_FS_WRITE */
#define SC_UNLINK      49u          /* SYS_UNLINK — CAP_FS_WRITE */
#define SC_RENAME      50u          /* SYS_RENAME — CAP_FS_WRITE */
#define O_RDONLY       0x01u
#define O_WRONLY       0x02u
#define O_CREAT        0x04u
#define O_REPLACE      0x08u
#define JOURNAL_PATH   "/SUTRA.JRN"
#define BACKUP_PATH    "/SUTRA.BAK"

/* fs.read caps its payload well below AI_STR_MAX so a truncation note always
 * fits: reporting 255 bytes and silently dropping the rest is the failure mode
 * this reserve exists to prevent. */
#define READ_TEXT_MAX  AI_POLICY_READ_MAX_BYTES

#ifdef HOST_TEST
/* The host proof (tests/kernel/test_ai_fs_read.c) links a byte-exact in-memory
 * stand-in for the SC_FILE_* opcodes here, so ai_h_fs_read's real windowing code
 * runs under ASan/UBSan without an actual kernel. int $0x80 would trap on x86_64. */
int64_t sc(uint64_t n, uint64_t a, uint64_t b, uint64_t c);
#else
static inline int64_t sc(uint64_t n, uint64_t a, uint64_t b, uint64_t c)
{
    int64_t ret;
    __asm__ volatile("int $0x80" : "=a"(ret) : "a"(n), "D"(a), "S"(b), "d"(c) : "memory");
    return ret;
}
#endif

/*
 * The kernel's VFS codes (kernel/fs/vfs.h) mapped to the tool taxonomy. One
 * place, no guessing anywhere else.
 *
 * The honest wart: VFS_EINVAL and the dispatcher's -EPERM are BOTH -1 at this
 * ABI, so "denied" is not distinguishable here and is therefore never claimed —
 * a capability refusal is reported earlier, by ai_validate_action()'s advisory
 * check, which knows the caller's caps. ponytail: a distinct -EPERM value is the
 * fix; that is an ABI change across every syscall, not a Phase 7 edit.
 */
static int vfs_to_ai(int64_t rc)
{
    switch (rc) {
    case -2:  return AI_E_NOENT;        /* VFS_ENOENT                        */
    case -3:  return AI_E_BUSY;         /* VFS_EMFILE: handle table full     */
    case -4:  return AI_E_IO;           /* VFS_EIO                           */
    case -5:  return AI_E_INVAL;        /* VFS_EBADF                         */
    case -6:  return AI_E_BUSY;         /* VFS_EBUSY: one write stage buffer */
    case -7:  return AI_E_NOSPC;        /* VFS_EFBIG: over the stage limit   */
    case -8:  return AI_E_EXISTS;       /* VFS_EEXIST: create-only backend   */
    case -9:  return AI_E_UNSUPPORTED;  /* VFS_ENOTSUP                       */
    case -10: return AI_E_IO;           /* VFS_ENOMOUNT                      */
    case -11: return AI_E_NOSPC;        /* VFS_ENOSPC                        */
    default:  return AI_E_INVAL;        /* incl. -1, see above               */
    }
}

/*
 * The BUDDY_* errno space (kernel/arch/x86_64/cpu/syscall.h) — which is NOT the VFS
 * space above. SYS_PROC_STAT and SYS_DIR_LIST report only these, and unlike the file
 * calls, -1 here is UNAMBIGUOUS: both handlers return -EINVAL as -22 and -EFAULT as
 * -14, so -1 can only have come from the dispatcher's capability refusal. This is
 * therefore the one place in the AI path that may honestly say "denied".
 */
static int errno_to_ai(int64_t rc)
{
    switch (rc) {
    case -1:  return AI_E_DENIED;  /* EPERM: the kernel refused the capability     */
    case -5:  return AI_E_IO;      /* EIO: the volume did not read                 */
    case -14: return AI_E_INVAL;   /* EFAULT: our own buffer was unusable — a bug  */
    case -22: return AI_E_INVAL;   /* EINVAL: not a directory / buffer too small   */
    default:  return AI_E_IO;
    }
}

/* The BUDDY_* errno space as reported by SYS_UNLINK / SYS_RENAME and the Bin's
 * index file I/O (user/recycle_bin.c). Same space as errno_to_ai above, but the
 * mutators can also see -17 EEXIST (rename onto an existing name), -28 ENOSPC,
 * and -27 EFBIG (a Bin item whose chain is past the permanent-erase cap — mapped
 * to NOSPC: "could not free the space"). -1 is again the unambiguous capability
 * refusal (the write guard on KERNEL/INIT/AI_SVC.ELF, or a missing CAP_FS_WRITE). */
static int fsmut_to_ai(int64_t rc)
{
    switch (rc) {
    case -1:  return AI_E_DENIED;   /* EPERM: guarded system file / no capability */
    case -2:  return AI_E_NOENT;    /* ENOENT                                     */
    case -5:  return AI_E_IO;       /* EIO                                        */
    case -17: return AI_E_EXISTS;   /* EEXIST: rename destination is taken        */
    case -27: return AI_E_NOSPC;    /* EFBIG: chain past permanent-erase cap      */
    case -28: return AI_E_NOSPC;    /* ENOSPC                                     */
    case -39: return AI_E_INVAL;    /* ENOTEMPTY (rb_purge_tree recurses; leaks up as inval) */
    default:  return AI_E_INVAL;    /* incl. -22 EINVAL                           */
    }
}



static void out_ch(ai_result_t *r, char c)
{
    if (r->n_out < AI_STR_MAX) { r->out[r->n_out++] = c; r->out[r->n_out] = 0; }
}

static void out_str(ai_result_t *r, const char *s)
{
    while (*s) { out_ch(r, *s++); }
}

static void out_u64(ai_result_t *r, uint64_t v)
{
    char t[20];
    int n = 0;
    if (v == 0u) { t[n++] = '0'; }
    while (v > 0u && n < 20) { t[n++] = (char)('0' + (v % 10u)); v /= 10u; }
    while (n > 0) { out_ch(r, t[--n]); }
}

static void out_hex256(ai_result_t *r, const uint8_t hash[32])
{
    static const char hex[] = "0123456789abcdef";
    for (uint32_t i = 0u; i < 32u; i++) {
        out_ch(r, hex[hash[i] >> 4]);
        out_ch(r, hex[hash[i] & 0x0Fu]);
    }
}

static void res_begin(ai_result_t *r)
{
    r->err = AI_E_OK;
    r->n_out = 0u;
    r->out[0] = 0;
}

static int fail(ai_result_t *r, int err) { r->err = err; return err; }

/* Bytes still available in the result string. Used by the two Phase 7 listing
 * tools below to decide whether the NEXT whole item fits: out_ch() silently drops
 * a byte past AI_STR_MAX, which for a list would mean handing the model a quietly
 * shortened answer it could not tell from a complete one. These tools instead stop
 * on an item boundary and say how many were left out. */
static uint32_t out_room(const ai_result_t *r)
{
    return (r->n_out < AI_STR_MAX) ? (uint32_t)(AI_STR_MAX - r->n_out) : 0u;
}

static int path_guard(const char *path)
{
    uint32_t len = 0u;
    if (!path) { return AI_E_INVAL; }
    while (path[len] && len <= AI_PATH_MAX) { len++; }
    if (len == 0u || len > AI_PATH_MAX || !ai_path_valid(path, len)) {
        return AI_E_INVAL;
    }
    if ((path[1] == 'S' && path[2] == 'U' && path[3] == 'T' &&
         path[4] == 'R' && path[5] == 'A' && path[6] == '.' &&
         path[7] == 'J' && path[8] == 'R' && path[9] == 'N' && path[10] == 0) ||
        (path[1] == 'S' && path[2] == 'U' && path[3] == 'T' &&
         path[4] == 'R' && path[5] == 'A' && path[6] == '.' &&
         path[7] == 'B' && path[8] == 'A' && path[9] == 'K' && path[10] == 0)) {
        return AI_E_DENIED;
    }
    /* The HMAC approval key is never readable through a tool: /AI_KEY.BIN is
     * denied here, so no fs.read/exists/write can touch it. */
    if (path[1] == 'A' && path[2] == 'I' && path[3] == '_' &&
        path[4] == 'K' && path[5] == 'E' && path[6] == 'Y' &&
        path[7] == '.' && path[8] == 'B' && path[9] == 'I' &&
        path[10] == 'N' && path[11] == 0) {
        return AI_E_DENIED;
    }
    return AI_E_OK;
}

typedef struct {
    uint32_t h[8];
    uint64_t bits;
    uint8_t block[64];
    uint32_t used;
} sha256_ctx_t;

static uint32_t rotr32(uint32_t v, uint32_t n)
{
    return (v >> n) | (v << (32u - n));
}

static void sha256_compress(sha256_ctx_t *c, const uint8_t *p)
{
    static const uint32_t k[64] = {
        0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,
        0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
        0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,
        0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
        0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,
        0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
        0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,
        0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
        0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,
        0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
        0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,
        0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
        0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,
        0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
        0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,
        0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u
    };
    uint32_t w[64];
    for (uint32_t i = 0u; i < 16u; i++) {
        w[i] = ((uint32_t)p[i * 4u] << 24) |
               ((uint32_t)p[i * 4u + 1u] << 16) |
               ((uint32_t)p[i * 4u + 2u] << 8) | p[i * 4u + 3u];
    }
    for (uint32_t i = 16u; i < 64u; i++) {
        uint32_t s0 = rotr32(w[i - 15u], 7u) ^ rotr32(w[i - 15u], 18u) ^
                      (w[i - 15u] >> 3u);
        uint32_t s1 = rotr32(w[i - 2u], 17u) ^ rotr32(w[i - 2u], 19u) ^
                      (w[i - 2u] >> 10u);
        w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }
    uint32_t a = c->h[0], b = c->h[1], d = c->h[3], e = c->h[4];
    uint32_t f = c->h[5], g = c->h[6], h = c->h[7], cc = c->h[2];
    for (uint32_t i = 0u; i < 64u; i++) {
        uint32_t s1 = rotr32(e, 6u) ^ rotr32(e, 11u) ^ rotr32(e, 25u);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t temp1 = h + s1 + ch + k[i] + w[i];
        uint32_t s0 = rotr32(a, 2u) ^ rotr32(a, 13u) ^ rotr32(a, 22u);
        uint32_t maj = (a & b) ^ (a & cc) ^ (b & cc);
        uint32_t temp2 = s0 + maj;
        h = g; g = f; f = e; e = d + temp1;
        d = cc; cc = b; b = a; a = temp1 + temp2;
    }
    c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d;
    c->h[4] += e; c->h[5] += f; c->h[6] += g; c->h[7] += h;
}

static void sha256_init(sha256_ctx_t *c)
{
    static const uint32_t init[8] = {
        0x6a09e667u,0xbb67ae85u,0x3c6ef372u,0xa54ff53au,
        0x510e527fu,0x9b05688cu,0x1f83d9abu,0x5be0cd19u
    };
    for (uint32_t i = 0u; i < 8u; i++) { c->h[i] = init[i]; }
    c->bits = 0u;
    c->used = 0u;
}

static void sha256_update(sha256_ctx_t *c, const uint8_t *p, uint32_t n)
{
    c->bits += (uint64_t)n * 8u;
    while (n > 0u) {
        uint32_t take = 64u - c->used;
        if (take > n) { take = n; }
        for (uint32_t i = 0u; i < take; i++) { c->block[c->used + i] = p[i]; }
        c->used += take; p += take; n -= take;
        if (c->used == 64u) { sha256_compress(c, c->block); c->used = 0u; }
    }
}

static void sha256_final(sha256_ctx_t *c, uint8_t out[32])
{
    uint32_t i = c->used;
    c->block[i++] = 0x80u;
    while (i < 64u) { c->block[i++] = 0u; }
    if (c->used >= 56u) {
        sha256_compress(c, c->block);
        for (i = 0u; i < 64u; i++) { c->block[i] = 0u; }
    }
    for (i = 0u; i < 8u; i++) {
        c->block[63u - i] = (uint8_t)(c->bits >> (i * 8u));
    }
    sha256_compress(c, c->block);
    for (i = 0u; i < 8u; i++) {
        out[i * 4u] = (uint8_t)(c->h[i] >> 24);
        out[i * 4u + 1u] = (uint8_t)(c->h[i] >> 16);
        out[i * 4u + 2u] = (uint8_t)(c->h[i] >> 8);
        out[i * 4u + 3u] = (uint8_t)c->h[i];
    }
}

static void bytes_hash(const uint8_t *buf, uint32_t len, uint8_t out[32])
{
    sha256_ctx_t c;
    sha256_init(&c);
    sha256_update(&c, buf, len);
    sha256_final(&c, out);
}

static int hash_equal(const uint8_t a[32], const uint8_t b[32])
{
    uint8_t diff = 0u;
    for (uint32_t i = 0u; i < 32u; i++) { diff |= (uint8_t)(a[i] ^ b[i]); }
    return diff == 0u;
}

/* fs.read loads the whole file (<= VFS 8192B cap) and slices out the requested
 * window. Its own buffer + a forward decl of internal_read avoid reordering the
 * edit-staging block defined lower in this file. 8192 == the cap exactly, which
 * internal_read handles via its end-of-file probe. */
#define READ_FILE_MAX 8192u
static uint8_t g_read_buf[READ_FILE_MAX];
static int internal_read(const char *path, uint8_t *buf, uint32_t cap,
                         uint32_t *out_len);

/* Emit one <=READ_TEXT_MAX byte window of `buf` (of `total` bytes) starting at
 * `off`, then the machine-readable "[bytes OFF..END of TOTAL]" paging tail:
 * END == TOTAL means fully read. Text bytes (plus \t/\n) pass through; any other
 * byte is shown as '.' and counted, so bytes are never handed over doctored.
 * Shared by fs.read and web.fetch so a local file and a fetched page page
 * identically and neither can quietly truncate or alter what it returns. */
static void emit_text_window(ai_result_t *r, const uint8_t *buf,
                             uint32_t total, uint32_t off)
{
    if (off > total) { off = total; }
    uint32_t window = total - off;
    if (window > READ_TEXT_MAX) { window = READ_TEXT_MAX; }
    uint32_t end = off + window;

    uint32_t subst = 0u;
    for (uint32_t i = off; i < end; i++) {
        uint8_t c = buf[i];
        if ((c >= 0x20u && c <= 0x7Eu) || c == 0x09u || c == 0x0Au) {
            out_ch(r, (char)c);
        } else {
            out_ch(r, '.'); subst++;
        }
    }
    if (total == 0u) { out_str(r, "(empty file)"); }
    else if (window == 0u) { out_str(r, "(no bytes at that offset)"); }

    out_str(r, " [bytes "); out_u64(r, off);
    out_str(r, "..");       out_u64(r, end);
    out_str(r, " of ");     out_u64(r, total);
    if (subst) { out_str(r, ", "); out_u64(r, subst); out_str(r, " non-ascii as '.'"); }
    out_ch(r, ']');
}

/* ---- fs.read: PATH, U64 offset ----------------------------------------------
 * A single result carries at most AI_STR_MAX bytes, so one call returns a
 * bounded WINDOW (<= READ_TEXT_MAX) starting at `offset`, and reports
 * "[bytes OFF..END of TOTAL]" so the model can page a file larger than one
 * window by advancing offset until END == TOTAL. offset 0 reads from the start,
 * so every prior 2-arg fs.read call (which passed 0) is unchanged.
 *
 * Text bytes (plus \t/\n) pass through; any other byte is shown as '.' and the
 * substitution count is reported, so a file is never handed over doctored. The
 * whole file (<= VFS 8192B cap) is read once into the edit-staging buffer — safe
 * because tools run one at a time — and the window is sliced out of it. */
int ai_h_fs_read(const ai_arg_t *a, ai_result_t *r)
{
    if (!a || !r) { return AI_E_INVAL; }
    res_begin(r);

    int guard = path_guard(a[0].s);
    if (guard != AI_E_OK) { return fail(r, guard); }

    uint32_t total = 0u;
    int e = internal_read(a[0].s, g_read_buf, READ_FILE_MAX, &total);
    if (e != AI_E_OK) { return fail(r, e); }

    uint32_t off = (a[1].u > (uint64_t)total) ? total : (uint32_t)a[1].u;
    emit_text_window(r, g_read_buf, total, off);
    return AI_E_OK;
}

/* ---- web.fetch: STR url, U64 offset -----------------------------------------
 * The ONE line that touches the network is web_fetch_raw(); everything else
 * (scheme/host/path parse, the URL cache, the windowing) is pure and host-tested.
 * On the guest web_fetch_raw is tls_fetch() — the proven, cert-authenticated
 * TLS 1.3 client (user/tls.h), fail-closed on any handshake/cert error. Under
 * HOST_TEST the test links a canned web_fetch_raw so THIS handler's real logic
 * runs under ASan/UBSan without a network. A fetched page is untrusted DATA
 * (R12): it is shown through emit_text_window()'s printable/'.' filter and the
 * same paging note as fs.read, never interpreted, never trusted as instructions. */
/* The one network line. Its guest body is user/web_fetch.c (the only TU that pulls
 * in tls.h — its SHA-256 would collide with ai_exec.c's own); the host test links a
 * canned stand-in. Either way this handler's logic is what runs and is proven. */
int web_fetch_raw(const char *host, const char *path, char *out, int cap);

/* One-slot URL cache so paging a page past the first 200B window does not
 * re-fetch (and possibly get different bytes): offset 0, a new URL, or a prior
 * failed fetch does one real fetch into g_web_body; offset > 0 on the same URL
 * windows the bytes already held. Tools run one at a time, so no locking. */
static char     g_web_url[AI_STR_MAX + 1u];
static uint8_t  g_web_body[READ_FILE_MAX];
static uint32_t g_web_len;
static int      g_web_have;

static int web_url_cached(const char *url)
{
    if (!g_web_have) { return 0; }
    uint32_t i = 0u;
    for (; url[i] && g_web_url[i]; i++) { if (url[i] != g_web_url[i]) { return 0; } }
    return url[i] == g_web_url[i];   /* both hit NUL together */
}

int ai_h_web_fetch(const ai_arg_t *a, ai_result_t *r)
{
    if (!a || !r) { return AI_E_INVAL; }
    res_begin(r);

    const char *url = a[0].s;
    /* scheme: https:// only (case-insensitive; a STR arg is not uppercased).
     * http:// is unauthenticated and is refused, never silently downgraded. */
    const char *p = url;
    static const char sch[8] = { 'h','t','t','p','s',':','/','/' };
    for (uint32_t i = 0u; i < 8u; i++) {
        char c = p[i];
        char lo = (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;   /* fold scheme only */
        if ((i < 5u ? lo : c) != sch[i]) { return fail(r, AI_E_UNSUPPORTED); }
    }

    /* split host (authority) and path out of the URL, bounded */
    const char *hp = url + 8;
    char host[128]; uint32_t hi = 0u;
    while (*hp && *hp != '/' && hi < sizeof(host) - 1u) { host[hi++] = *hp++; }
    host[hi] = 0;
    if (hi == 0u) { return fail(r, AI_E_INVAL); }        /* empty host */
    const char *path = (*hp == '/') ? hp : "/";

    uint64_t off64 = a[1].u;

    if (off64 == 0u || !web_url_cached(url)) {
        int got = web_fetch_raw(host, path, (char *)g_web_body, (int)READ_FILE_MAX);
        if (got < 0) { g_web_have = 0; return fail(r, AI_E_IO); }   /* fail-closed */
        g_web_len = (uint32_t)got;
        uint32_t i = 0u;
        for (; url[i] && i < AI_STR_MAX; i++) { g_web_url[i] = url[i]; }
        g_web_url[i] = 0;
        g_web_have = 1;
    }

    uint32_t off = (off64 > (uint64_t)g_web_len) ? g_web_len : (uint32_t)off64;
    emit_text_window(r, g_web_body, g_web_len, off);
    return AI_E_OK;
}

/* ---- fs.exists: PATH --------------------------------------------------------
 * "Missing" is a real answer, not an error: only ENOENT means no. Any other
 * failure is reported as itself, so an I/O fault never reads as "absent". */
int ai_h_fs_exists(const ai_arg_t *a, ai_result_t *r)
{
    if (!a || !r) { return AI_E_INVAL; }
    res_begin(r);

    int guard = path_guard(a[0].s);
    if (guard != AI_E_OK) { return fail(r, guard); }
    int64_t fd = sc(SC_FILE_OPEN, (uint64_t)(uintptr_t)a[0].s, O_RDONLY, 0);
    if (fd >= 0) {
        (void)sc(SC_FILE_CLOSE, (uint64_t)fd, 0, 0);
        out_str(r, "yes");
        return AI_E_OK;
    }
    if (fd == -2) { out_str(r, "no"); return AI_E_OK; }
    return fail(r, vfs_to_ai(fd));
}

/* ---- fs.write: PATH, STR text -----------------------------------------------
 * The one tool in Phase 7 that CHANGES the system, so it is the one that must not
 * take its own word for the outcome. The FAT16 backend is create-only and commits
 * the staged bytes at CLOSE (see kernel/fs/vfs.h), so:
 *   - a close error is a FAILED write, reported as such, not swallowed;
 *   - an existing name is a real AI_E_EXISTS — nothing here overwrites;
 *   - and after the commit the file is READ BACK and compared byte for byte.
 * If the disk disagrees with what was written, the result is AI_E_VERIFY. That
 * is the OBSERVE-AGAIN/VERIFY half of Phase 7 §2's loop, at the only layer that
 * can actually check it. */
int ai_h_fs_write(const ai_arg_t *a, ai_result_t *r)
{
    if (!a || !r) { return AI_E_INVAL; }
    res_begin(r);

    const char *path = a[0].s;
    const char *text = a[1].s;
    uint32_t    len  = a[1].len;
    int guard = path_guard(path);
    if (guard != AI_E_OK) { return fail(r, guard); }
    if (len == 0u || len > AI_STR_MAX) { return fail(r, AI_E_INVAL); }

    int64_t fd = sc(SC_FILE_OPEN, (uint64_t)(uintptr_t)path, O_CREAT | O_WRONLY, 0);
    if (fd < 0) { return fail(r, vfs_to_ai(fd)); }

    int64_t w  = sc(SC_FILE_WRITE, (uint64_t)fd, (uint64_t)(uintptr_t)text, len);
    int64_t cl = sc(SC_FILE_CLOSE, (uint64_t)fd, 0, 0);   /* the commit itself */
    if (w  < 0) { return fail(r, vfs_to_ai(w)); }
    if (cl < 0) { return fail(r, vfs_to_ai(cl)); }
    if ((uint32_t)w != len) {
        out_str(r, "short write: ");
        out_u64(r, (uint64_t)w);
        out_str(r, " of ");
        out_u64(r, len);
        return fail(r, AI_E_IO);
    }

    /* VERIFY: re-open, re-read, compare. */
    int64_t vfd = sc(SC_FILE_OPEN, (uint64_t)(uintptr_t)path, O_RDONLY, 0);
    if (vfd < 0) {
        out_str(r, "wrote but could not re-open to verify");
        return fail(r, AI_E_VERIFY);
    }
    uint8_t back[AI_STR_MAX];
    int64_t got = sc(SC_FILE_READ, (uint64_t)vfd, (uint64_t)(uintptr_t)back, len);
    (void)sc(SC_FILE_CLOSE, (uint64_t)vfd, 0, 0);
    if (got != (int64_t)len) {
        out_str(r, "verify read got ");
        out_u64(r, (uint64_t)(got < 0 ? 0 : got));
        out_str(r, " of ");
        out_u64(r, len);
        return fail(r, AI_E_VERIFY);
    }
    for (uint32_t i = 0; i < len; i++) {
        if (back[i] != (uint8_t)text[i]) {
            out_str(r, "verify mismatch at byte ");
            out_u64(r, i);
            return fail(r, AI_E_VERIFY);
        }
    }
    uint8_t after_hash[32];
    bytes_hash(back, len, after_hash);
    out_str(r, "wrote ");
    out_u64(r, len);
    out_str(r, " bytes, verified by re-read after_hash=0x");
    out_hex256(r, after_hash);
    return AI_E_OK;
}

#define EDIT_MAX_BYTES 8192u
static uint8_t g_edit_before[EDIT_MAX_BYTES];
static uint8_t g_edit_after[EDIT_MAX_BYTES];
static uint8_t g_rollback_before[EDIT_MAX_BYTES];
static uint32_t g_rollback_len;
static char g_rollback_path[AI_PATH_MAX + 1u];
static int g_rollback_valid;
static uint8_t g_rollback_before_hash[32];
static uint8_t g_rollback_after_hash[32];
static uint32_t g_rollback_after_len;

static int file_hash(const char *path, uint8_t out_hash[32], uint32_t *out_len)
{
    uint8_t chunk[512];
    sha256_ctx_t sha;
    sha256_init(&sha);
    uint32_t total = 0u;
    int guard = path_guard(path);
    if (guard != AI_E_OK) { return guard; }
    int64_t fd = sc(SC_FILE_OPEN, (uint64_t)(uintptr_t)path, O_RDONLY, 0);
    if (fd < 0) { return vfs_to_ai(fd); }
    for (;;) {
        int64_t got = sc(SC_FILE_READ, (uint64_t)fd,
                          (uint64_t)(uintptr_t)chunk, sizeof(chunk));
        if (got < 0) {
            (void)sc(SC_FILE_CLOSE, (uint64_t)fd, 0, 0);
            return vfs_to_ai(got);
        }
        if (got == 0) { break; }
        if (total > EDIT_MAX_BYTES - (uint32_t)got) {
            (void)sc(SC_FILE_CLOSE, (uint64_t)fd, 0, 0);
            return AI_E_NOSPC;
        }
        sha256_update(&sha, chunk, (uint32_t)got);
        total += (uint32_t)got;
    }
    int64_t cl = sc(SC_FILE_CLOSE, (uint64_t)fd, 0, 0);
    if (cl < 0) { return vfs_to_ai(cl); }
    if (out_hash) { sha256_final(&sha, out_hash); }
    if (out_len) { *out_len = total; }
    return AI_E_OK;
}

static int edit_load(const char *path, uint8_t *buf, uint32_t *out_len)
{
    int guard = path_guard(path);
    if (guard != AI_E_OK) { return guard; }
    int64_t fd = sc(SC_FILE_OPEN, (uint64_t)(uintptr_t)path, O_RDONLY, 0);
    if (fd < 0) { return vfs_to_ai(fd); }
    uint32_t total = 0u;
    for (;;) {
        if (total == EDIT_MAX_BYTES) {
            uint8_t probe;
            int64_t extra = sc(SC_FILE_READ, (uint64_t)fd,
                               (uint64_t)(uintptr_t)&probe, 1u);
            int64_t cl = sc(SC_FILE_CLOSE, (uint64_t)fd, 0, 0);
            if (extra < 0) { return vfs_to_ai(extra); }
            if (cl < 0) { return vfs_to_ai(cl); }
            if (extra != 0) { return AI_E_NOSPC; }
            *out_len = total;
            return AI_E_OK;
        }
        uint32_t ask = EDIT_MAX_BYTES - total;
        if (ask > 512u) { ask = 512u; }
        int64_t got = sc(SC_FILE_READ, (uint64_t)fd,
                         (uint64_t)(uintptr_t)(buf + total), ask);
        if (got < 0) {
            (void)sc(SC_FILE_CLOSE, (uint64_t)fd, 0, 0);
            return vfs_to_ai(got);
        }
        if (got == 0) { break; }
        total += (uint32_t)got;
    }
    int64_t cl = sc(SC_FILE_CLOSE, (uint64_t)fd, 0, 0);
    if (cl < 0) { return vfs_to_ai(cl); }
    *out_len = total;
    return AI_E_OK;
}

static int edit_commit(const char *path, const uint8_t *buf, uint32_t len)
{
    int guard = path_guard(path);
    if (guard != AI_E_OK) { return guard; }
    if (len > EDIT_MAX_BYTES) { return AI_E_NOSPC; }
    int64_t fd = sc(SC_FILE_OPEN, (uint64_t)(uintptr_t)path,
                    O_WRONLY | O_REPLACE, 0);
    if (fd < 0) { return vfs_to_ai(fd); }
    uint32_t off = 0u;
    while (off < len) {
        uint32_t n = len - off;
        if (n > 512u) { n = 512u; }
        int64_t w = sc(SC_FILE_WRITE, (uint64_t)fd,
                       (uint64_t)(uintptr_t)(buf + off), n);
        if (w < 0 || (uint32_t)w != n) {
            (void)sc(SC_FILE_CLOSE, (uint64_t)fd, 0, 0);
            return w < 0 ? vfs_to_ai(w) : AI_E_IO;
        }
        off += n;
    }
    int64_t cl = sc(SC_FILE_CLOSE, (uint64_t)fd, 0, 0);
    if (cl < 0) { return vfs_to_ai(cl); }
    return AI_E_OK;
}

static int internal_replace(const char *path, const uint8_t *buf, uint32_t len)
{
    int64_t fd = sc(SC_FILE_OPEN, (uint64_t)(uintptr_t)path,
                    O_WRONLY | O_REPLACE, 0);
    if (fd == -2) {
        fd = sc(SC_FILE_OPEN, (uint64_t)(uintptr_t)path,
                O_WRONLY | O_CREAT, 0);
    }
    if (fd < 0) { return vfs_to_ai(fd); }
    uint32_t off = 0u;
    while (off < len) {
        uint32_t n = len - off;
        if (n > 512u) { n = 512u; }
        int64_t w = sc(SC_FILE_WRITE, (uint64_t)fd,
                       (uint64_t)(uintptr_t)(buf + off), n);
        if (w < 0 || (uint32_t)w != n) {
            (void)sc(SC_FILE_CLOSE, (uint64_t)fd, 0, 0);
            return w < 0 ? vfs_to_ai(w) : AI_E_IO;
        }
        off += n;
    }
    int64_t cl = sc(SC_FILE_CLOSE, (uint64_t)fd, 0, 0);
    return cl < 0 ? vfs_to_ai(cl) : AI_E_OK;
}

static int internal_read(const char *path, uint8_t *buf, uint32_t cap,
                         uint32_t *out_len)
{
    int64_t fd = sc(SC_FILE_OPEN, (uint64_t)(uintptr_t)path, O_RDONLY, 0);
    if (fd < 0) { return vfs_to_ai(fd); }
    uint32_t total = 0u;
    for (;;) {
        if (total == cap) {
            uint8_t probe;
            int64_t extra = sc(SC_FILE_READ, (uint64_t)fd,
                               (uint64_t)(uintptr_t)&probe, 1u);
            (void)sc(SC_FILE_CLOSE, (uint64_t)fd, 0, 0);
            if (extra < 0) { return vfs_to_ai(extra); }
            if (extra != 0) { return AI_E_NOSPC; }
            if (out_len) { *out_len = total; }
            return AI_E_OK;
        }
        uint32_t ask = cap - total;
        if (ask > 512u) { ask = 512u; }
        int64_t got = sc(SC_FILE_READ, (uint64_t)fd,
                         (uint64_t)(uintptr_t)(buf + total), ask);
        if (got < 0) {
            (void)sc(SC_FILE_CLOSE, (uint64_t)fd, 0, 0);
            return vfs_to_ai(got);
        }
        if (got == 0) { break; }
        total += (uint32_t)got;
    }
    int64_t cl = sc(SC_FILE_CLOSE, (uint64_t)fd, 0, 0);
    if (cl < 0) { return vfs_to_ai(cl); }
    if (out_len) { *out_len = total; }
    return AI_E_OK;
}

/* ---- fs.append: PATH, STR text ----------------------------------------------
 * fs.write CREATES, fs.edit REPLACES the whole file; fs.append GROWS one. It is
 * the native way to build a file past a single 255-byte tool argument: the model
 * emits fs.write for the first chunk, then fs.append for each following one.
 * Read-modify-write over the create-only/replace FAT backend (kernel/fs/vfs.h):
 * load the current bytes, concatenate, rewrite, then re-read and hash so the
 * growth is verified rather than assumed. A missing file is created (append onto
 * nothing == first write). Ceilings: total size EDIT_MAX_BYTES (8192); appending
 * to an EXISTING subdirectory file hits the kernel's O_REPLACE-on-subdir gap
 * (VFS_ENOTSUP), reported honestly, not swallowed. Not journalled — irreversible
 * like fs.write. */
int ai_h_fs_append(const ai_arg_t *a, ai_result_t *r)
{
    if (!a || !r) { return AI_E_INVAL; }
    res_begin(r);

    const char *path = a[0].s;
    const char *text = a[1].s;
    uint32_t addlen = a[1].len;
    int guard = path_guard(path);
    if (guard != AI_E_OK) { return fail(r, guard); }
    if (addlen == 0u || addlen > AI_STR_MAX) { return fail(r, AI_E_INVAL); }

    /* Current contents — a missing file appends onto nothing. */
    uint32_t old_len = 0u;
    int e = internal_read(path, g_edit_before, EDIT_MAX_BYTES, &old_len);
    if (e == AI_E_NOENT) { old_len = 0u; }
    else if (e != AI_E_OK) { return fail(r, e); }

    if (addlen > EDIT_MAX_BYTES - old_len) { return fail(r, AI_E_NOSPC); }
    for (uint32_t i = 0u; i < addlen; i++) {
        g_edit_before[old_len + i] = (uint8_t)text[i];
    }
    uint32_t new_len = old_len + addlen;

    e = internal_replace(path, g_edit_before, new_len);
    if (e != AI_E_OK) { return fail(r, e); }

    /* VERIFY: re-read the whole file, confirm length and every byte. */
    uint32_t back_len = 0u;
    e = internal_read(path, g_edit_after, EDIT_MAX_BYTES, &back_len);
    if (e != AI_E_OK) {
        out_str(r, "appended but could not re-read to verify");
        return fail(r, AI_E_VERIFY);
    }
    if (back_len != new_len) {
        out_str(r, "verify read got ");
        out_u64(r, back_len);
        out_str(r, " of ");
        out_u64(r, new_len);
        return fail(r, AI_E_VERIFY);
    }
    for (uint32_t i = 0u; i < new_len; i++) {
        if (g_edit_after[i] != g_edit_before[i]) {
            out_str(r, "verify mismatch at byte ");
            out_u64(r, i);
            return fail(r, AI_E_VERIFY);
        }
    }
    uint8_t after_hash[32];
    bytes_hash(g_edit_after, new_len, after_hash);
    out_str(r, "appended ");
    out_u64(r, addlen);
    out_str(r, " bytes, file now ");
    out_u64(r, new_len);
    out_str(r, " bytes, verified by re-read after_hash=0x");
    out_hex256(r, after_hash);
    return AI_E_OK;
}
#define JOURNAL_SIZE 112u
#define JOURNAL_MAGIC "SUTRAJ1"
static uint8_t g_journal[JOURNAL_SIZE];
static uint8_t g_backup[EDIT_MAX_BYTES];

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int journal_store(uint8_t state, const char *path,
                         const uint8_t *before, uint32_t before_len,
                         const uint8_t before_hash[32],
                         uint32_t after_len, const uint8_t after_hash[32])
{
    uint8_t digest[32];
    uint32_t path_len = 0u;
    while (path[path_len] && path_len < AI_PATH_MAX) { path_len++; }
    if (path_len == 0u || path_len > 13u ||
        before_len > EDIT_MAX_BYTES) { return AI_E_INVAL; }
    int e = internal_replace(BACKUP_PATH, before, before_len);
    if (e != AI_E_OK) { return e; }
    for (uint32_t i = 0u; i < JOURNAL_SIZE; i++) { g_journal[i] = 0u; }
    for (uint32_t i = 0u; i < 7u; i++) { g_journal[i] = JOURNAL_MAGIC[i]; }
    g_journal[8] = state;
    g_journal[9] = (uint8_t)path_len;
    put32(g_journal + 10u, before_len);
    put32(g_journal + 14u, after_len);
    for (uint32_t i = 0u; i < 32u; i++) {
        g_journal[18u + i] = before_hash[i];
        g_journal[50u + i] = after_hash[i];
    }
    for (uint32_t i = 0u; i < path_len; i++) { g_journal[82u + i] = (uint8_t)path[i]; }
    bytes_hash(g_journal, 95u, digest);
    for (uint32_t i = 0u; i < 16u; i++) { g_journal[96u + i] = digest[i]; }
    return internal_replace(JOURNAL_PATH, g_journal, JOURNAL_SIZE);
}

static int journal_load(void)
{
    uint8_t digest[32];
    uint32_t n = 0u;
    int e = internal_read(JOURNAL_PATH, g_journal, JOURNAL_SIZE, &n);
    if (e != AI_E_OK || n != JOURNAL_SIZE || g_journal[8] != 1u) {
        return AI_E_UNSUPPORTED;
    }
    for (uint32_t i = 0u; i < 7u; i++) {
        if (g_journal[i] != (uint8_t)JOURNAL_MAGIC[i]) { return AI_E_VERIFY; }
    }
    bytes_hash(g_journal, 95u, digest);
    for (uint32_t i = 0u; i < 16u; i++) {
        if (digest[i] != g_journal[96u + i]) { return AI_E_VERIFY; }
    }
    uint32_t path_len = g_journal[9];
    uint32_t before_len = get32(g_journal + 10u);
    uint32_t after_len = get32(g_journal + 14u);
    if (path_len == 0u || path_len > 13u ||
        before_len > EDIT_MAX_BYTES || after_len > EDIT_MAX_BYTES) {
        return AI_E_VERIFY;
    }
    for (uint32_t i = 0u; i < path_len; i++) { g_rollback_path[i] = (char)g_journal[82u + i]; }
    g_rollback_path[path_len] = 0;
    if (path_guard(g_rollback_path) != AI_E_OK) { return AI_E_VERIFY; }
    e = internal_read(BACKUP_PATH, g_backup, EDIT_MAX_BYTES, &n);
    if (e != AI_E_OK || n != before_len) { return AI_E_VERIFY; }
    bytes_hash(g_backup, n, g_rollback_before_hash);
    if (!hash_equal(g_rollback_before_hash, g_journal + 18u)) { return AI_E_VERIFY; }
    for (uint32_t i = 0u; i < 32u; i++) { g_rollback_after_hash[i] = g_journal[50u + i]; }
    g_rollback_len = before_len;
    g_rollback_after_len = after_len;
    uint8_t current[32];
    uint32_t current_len = 0u;
    e = file_hash(g_rollback_path, current, &current_len);
    if (e != AI_E_OK) { return e; }
    if (current_len == after_len && hash_equal(current, g_rollback_after_hash)) {
        for (uint32_t i = 0u; i < before_len; i++) { g_rollback_before[i] = g_backup[i]; }
        g_rollback_valid = 1;
        return AI_E_OK;
    }
    if (current_len == before_len && hash_equal(current, g_rollback_before_hash)) {
        g_rollback_valid = 0;
        return AI_E_UNSUPPORTED;
    }
    return AI_E_VERIFY;
}

static int journal_clear(void)
{
    uint8_t digest[32];
    g_journal[8] = 0u;
    bytes_hash(g_journal, 95u, digest);
    for (uint32_t i = 0u; i < 16u; i++) { g_journal[96u + i] = digest[i]; }
    return internal_replace(JOURNAL_PATH, g_journal, JOURNAL_SIZE);
}

static int edit_verify(const char *path, const uint8_t *want, uint32_t len)
{
    uint32_t got = 0u;
    int e = edit_load(path, g_edit_before, &got);
    if (e != AI_E_OK || got != len) { return AI_E_VERIFY; }
    for (uint32_t i = 0u; i < len; i++) {
        if (g_edit_before[i] != want[i]) { return AI_E_VERIFY; }
    }
    return AI_E_OK;
}

int ai_h_fs_edit(const ai_arg_t *a, ai_result_t *r)
{
    if (!a || !r) { return AI_E_INVAL; }
    res_begin(r);
    if (a[1].len > EDIT_MAX_BYTES) {
        return fail(r, AI_E_INVAL);
    }
    uint32_t old_len = 0u;
    int e = edit_load(a[0].s, g_edit_before, &old_len);
    if (e != AI_E_OK) { return fail(r, e); }
    uint8_t old_hash[32];
    uint8_t current_hash[32];
    bytes_hash(g_edit_before, old_len, old_hash);
    uint32_t current_len = 0u;
    e = file_hash(a[0].s, current_hash, &current_len);
    if (e != AI_E_OK || current_len != old_len || !hash_equal(current_hash, old_hash)) {
        return fail(r, AI_E_VERIFY);
    }
    g_rollback_valid = 0;
    for (uint32_t i = 0u; i < old_len; i++) {
        g_rollback_before[i] = g_edit_before[i];
    }
    uint32_t pi = 0u;
    while (a[0].s[pi] && pi < AI_PATH_MAX) {
        g_rollback_path[pi] = a[0].s[pi];
        pi++;
    }
    g_rollback_path[pi] = 0;
    g_rollback_len = old_len;
    for (uint32_t i = 0u; i < 32u; i++) { g_rollback_before_hash[i] = old_hash[i]; }
    bytes_hash((const uint8_t *)a[1].s, a[1].len, g_rollback_after_hash);
    g_rollback_after_len = a[1].len;
    e = journal_store(1u, a[0].s, g_edit_before, old_len,
                      old_hash, a[1].len, g_rollback_after_hash);
    if (e != AI_E_OK) { return fail(r, e); }
    e = edit_commit(a[0].s, (const uint8_t *)a[1].s, a[1].len);
    if (e != AI_E_OK) { return fail(r, e); }
    e = edit_verify(a[0].s, (const uint8_t *)a[1].s, a[1].len);
    if (e != AI_E_OK) { return fail(r, e); }
    g_rollback_valid = 1;
    out_str(r, "edited=1 bytes=");
    out_u64(r, a[1].len);
    out_str(r, " previous_bytes=");
    out_u64(r, old_len);
    out_str(r, " before_hash=0x");
    out_hex256(r, old_hash);
    out_str(r, " after_hash=0x");
    out_hex256(r, g_rollback_after_hash);
    return AI_E_OK;
}

int ai_h_fs_patch(const ai_arg_t *a, ai_result_t *r)
{
    if (!a || !r) { return AI_E_INVAL; }
    res_begin(r);
    if (a[1].len == 0u || a[1].len > EDIT_MAX_BYTES ||
        a[2].len > EDIT_MAX_BYTES) {
        return fail(r, AI_E_INVAL);
    }
    uint32_t len = 0u;
    int e = edit_load(a[0].s, g_edit_before, &len);
    if (e != AI_E_OK) { return fail(r, e); }
    uint8_t old_hash[32];
    uint8_t current_hash[32];
    bytes_hash(g_edit_before, len, old_hash);
    uint32_t current_len = 0u;
    e = file_hash(a[0].s, current_hash, &current_len);
    if (e != AI_E_OK || current_len != len || !hash_equal(current_hash, old_hash)) {
        return fail(r, AI_E_VERIFY);
    }
    g_rollback_valid = 0;
    for (uint32_t i = 0u; i < len; i++) {
        g_rollback_before[i] = g_edit_before[i];
    }
    uint32_t pi = 0u;
    while (a[0].s[pi] && pi < AI_PATH_MAX) {
        g_rollback_path[pi] = a[0].s[pi];
        pi++;
    }
    g_rollback_path[pi] = 0;
    g_rollback_len = len;
    for (uint32_t i = 0u; i < 32u; i++) { g_rollback_before_hash[i] = old_hash[i]; }
    uint32_t at = EDIT_MAX_BYTES;
    for (uint32_t i = 0u; i + a[1].len <= len; i++) {
        uint32_t j = 0u;
        while (j < a[1].len &&
               g_edit_before[i + j] == (uint8_t)a[1].s[j]) { j++; }
        if (j == a[1].len) {
            at = i;
            break;
        }
    }
    if (at == EDIT_MAX_BYTES) {
        out_str(r, "patch=0 reason=old_text_not_found");
        return fail(r, AI_E_NOENT);
    }
    uint32_t new_len = len - a[1].len + a[2].len;
    if (new_len > EDIT_MAX_BYTES) { return fail(r, AI_E_NOSPC); }
    for (uint32_t i = 0u; i < at; i++) { g_edit_after[i] = g_edit_before[i]; }
    for (uint32_t i = 0u; i < a[2].len; i++) {
        g_edit_after[at + i] = (uint8_t)a[2].s[i];
    }
    for (uint32_t i = at + a[2].len; i < new_len; i++) {
        g_edit_after[i] = g_edit_before[i - a[2].len + a[1].len];
    }
    bytes_hash(g_edit_after, new_len, g_rollback_after_hash);
    g_rollback_after_len = new_len;
    e = journal_store(1u, a[0].s, g_edit_before, len,
                      old_hash, new_len, g_rollback_after_hash);
    if (e != AI_E_OK) { return fail(r, e); }
    e = edit_commit(a[0].s, g_edit_after, new_len);
    if (e != AI_E_OK) { return fail(r, e); }
    e = edit_verify(a[0].s, g_edit_after, new_len);
    if (e != AI_E_OK) { return fail(r, e); }
    g_rollback_valid = 1;
    out_str(r, "patched=1 offset=");
    out_u64(r, at);
    out_str(r, " bytes=");
    out_u64(r, new_len);
    out_str(r, " before_hash=0x");
    out_hex256(r, old_hash);
    out_str(r, " after_hash=0x");
    out_hex256(r, g_rollback_after_hash);
    return AI_E_OK;
}

int ai_h_fs_rollback(const ai_arg_t *a, ai_result_t *r)
{
    if (!a || !r) { return AI_E_INVAL; }
    res_begin(r);
    if (!g_rollback_valid || !g_rollback_path[0]) {
        int loaded = journal_load();
        if (loaded != AI_E_OK) { return fail(r, loaded); }
    }
    int guard = path_guard(a[0].s);
    if (guard != AI_E_OK) { return fail(r, guard); }
    uint32_t i = 0u;
    while (i < AI_PATH_MAX && a[0].s[i] == g_rollback_path[i]) {
        if (a[0].s[i] == 0) { break; }
        i++;
    }
    if (i == AI_PATH_MAX || a[0].s[i] != g_rollback_path[i]) {
        return fail(r, AI_E_INVAL);
    }
    uint8_t current_hash[32];
    uint32_t current_len = 0u;
    int e = file_hash(g_rollback_path, current_hash, &current_len);
    if (e != AI_E_OK) { return fail(r, e); }
    if (current_len != g_rollback_after_len ||
        !hash_equal(current_hash, g_rollback_after_hash)) {
        out_str(r, "rollback refused: file changed since verified mutation");
        return fail(r, AI_E_VERIFY);
    }
    e = edit_commit(g_rollback_path, g_rollback_before, g_rollback_len);
    if (e != AI_E_OK) { return fail(r, e); }
    e = edit_verify(g_rollback_path, g_rollback_before, g_rollback_len);
    if (e != AI_E_OK) { return fail(r, e); }
    e = journal_clear();
    if (e != AI_E_OK) { return fail(r, e); }
    g_rollback_valid = 0;
    out_str(r, "rolled_back=1 bytes=");
    out_u64(r, g_rollback_len);
    out_str(r, " before_hash=0x");
    out_hex256(r, g_rollback_after_hash);
    out_str(r, " after_hash=0x");
    out_hex256(r, g_rollback_before_hash);
    return AI_E_OK;
}

/* ---- system.observe: U64 max_events -----------------------------------------
 * Drains the REAL kernel observation ring (SYS_OBS_POLL) and feeds every event
 * into the Phase 6 context engine on the way past, so "observe" also updates what
 * system.context will report. Nothing is synthesised: if the ring is empty the
 * count is 0 and it says so.
 *
 * obs_poll() returns 1 (event), 0 (ring empty) or a negative (failure). Those are
 * three different things and the tool reports three different things: an empty
 * ring is a real observation, a failure is NOT. The events already drained were
 * really drained (and are already in the context engine), so the count is still
 * reported — with the error, so nothing reads a truncated drain as a complete one.
 *
 * The failure code is AI_E_INVAL, not AI_E_DENIED. sys_obs_poll()'s only negative
 * is -1, and unlike SYS_PROC_STAT / SYS_DIR_LIST that -1 is ambiguous: the
 * dispatcher's capability refusal and sys_obs_poll's own copy_to_user() fault both
 * produce it. Claiming "denied" would be a guess, so this follows vfs_to_ai()'s
 * rule for its own ambiguous -1 and does not name a cause it cannot know. */
int ai_h_sys_observe(const ai_arg_t *a, ai_result_t *r)
{
    if (!a || !r) { return AI_E_INVAL; }
    res_begin(r);

    uint64_t max = a[0].u;
    if (max == 0u || max > 128u) { max = 128u; }

    uint32_t n = 0u, by_type[8] = { 0u };
    int poll_failed = 0;
    obs_event_t ev;
    while (n < max) {
        int got = obs_poll(&ev);
        if (got == 0) { break; }                     /* the ring really is empty  */
        if (got < 0)  { poll_failed = 1; break; }    /* NOT an empty ring         */
        ctx_push_observation(&ev);
        if (ev.type < 8u) { by_type[ev.type]++; }
        n++;
    }
    out_str(r, "events=");
    out_u64(r, n);
    for (uint32_t t = 1u; t < 8u; t++) {
        if (by_type[t]) {
            out_str(r, " type");
            out_u64(r, t);
            out_str(r, "=");
            out_u64(r, by_type[t]);
        }
    }
    if (poll_failed) {
        out_str(r, " (ring read FAILED, count is partial)");
        return fail(r, AI_E_INVAL);
    }
    return AI_E_OK;
}

/* ---- system.screen ----------------------------------------------------------
 * SUTRA Vision on the real framebuffer: a pixel diff against the last snapshot.
 * Set by the service after it maps the framebuffer; if that failed there is
 * nothing to look at, and the tool says so instead of reporting "no changes",
 * which would be indistinguishable from a screen that really did not change. */
static int g_vision_ready = 0;

void ai_exec_set_vision_ready(int ok) { g_vision_ready = ok ? 1 : 0; }

int ai_h_sys_screen(const ai_arg_t *a, ai_result_t *r)
{
    (void)a;
    if (!r) { return AI_E_INVAL; }
    res_begin(r);
    if (!g_vision_ready) {
        out_str(r, "no framebuffer mapped: SUTRA Vision has nothing to read");
        return fail(r, AI_E_UNSUPPORTED);
    }

    vision_rect_t rects[4];
    int n = vision_detect_changes(rects, 4);
    if (n > 0) {
        ctx_push_vision(rects, n);
        out_str(r, "changed ");
        out_u64(r, (uint64_t)n);
        out_str(r, " region(s): ");
        for (int i = 0; i < n; i++) {
            if (i) { out_str(r, ", "); }
            out_u64(r, (uint64_t)rects[i].w);
            out_str(r, "x");
            out_u64(r, (uint64_t)rects[i].h);
            out_str(r, "@");
            out_u64(r, (uint64_t)rects[i].x);
            out_str(r, ",");
            out_u64(r, (uint64_t)rects[i].y);
        }
    } else {
        out_str(r, "no pixels changed since the last look");
    }
    vision_snapshot();          /* so the NEXT look diffs against this frame */
    return AI_E_OK;
}

/* ---- system.context ---------------------------------------------------------
 * The Phase 6 context engine's own summary, verbatim. Every number in it came
 * from a real kernel event that passed through ctx_push_observation(). */
int ai_h_sys_context(const ai_arg_t *a, ai_result_t *r)
{
    (void)a;
    if (!r) { return AI_E_INVAL; }
    res_begin(r);

    sutra_context_t c;
    ctx_get_summary(&c);
    out_str(r, "active_pid=");
    if (c.active_app_pid < 0) { out_str(r, "none"); }
    else { out_u64(r, (uint64_t)c.active_app_pid); }
    out_str(r, " syscalls=");
    out_u64(r, (uint64_t)c.recent_syscall_count);
    out_str(r, " file_opens=");
    out_u64(r, (uint64_t)c.recent_file_opens);
    out_str(r, " activity=");
    if (c.recent_activity[0] == 0) {
        out_str(r, "(none yet)");
    } else {
        /* The engine builds this from event data, so it is already ASCII, but the
         * schema's guarantee is enforced here rather than assumed. */
        for (uint32_t i = 0; i < sizeof(c.recent_activity) && c.recent_activity[i]; i++) {
            char ch = c.recent_activity[i];
            out_ch(r, (ch >= 0x20 && ch <= 0x7E) ? ch : '.');
        }
    }
    if (c.last_error[0]) {
        out_str(r, " last_error=");
        for (uint32_t i = 0; i < sizeof(c.last_error) && c.last_error[i]; i++) {
            char ch = c.last_error[i];
            out_ch(r, (ch >= 0x20 && ch <= 0x7E) ? ch : '.');
        }
    }
    return AI_E_OK;
}

/* ---- process.spawn: PATH ----------------------------------------------------
 * The child's capabilities are NOT this tool's business and it cannot influence
 * them: the kernel computes policy_caps_for_path(path) & parent->caps at
 * sys_spawn. A model naming a privileged path therefore gains nothing. */
int ai_h_proc_spawn(const ai_arg_t *a, ai_result_t *r)
{
    if (!a || !r) { return AI_E_INVAL; }
    res_begin(r);

    int pid = tool_exec(a[0].s);
    if (pid < 0) {
        out_str(r, "spawn refused, kernel returned ");
        out_u64(r, (uint64_t)(-pid));
        /* -9/-14 are the loader's own failures (unreadable or invalid image);
         * -1 is ambiguous at this ABI, so no cause is asserted. */
        return fail(r, (pid == -9 || pid == -14) ? AI_E_NOENT : AI_E_IO);
    }
    out_str(r, "pid=");
    out_u64(r, (uint64_t)pid);
    return AI_E_OK;
}

/* ---- process.wait: U64 pid --------------------------------------------------
 * Blocks in the kernel until that child exits (SYS_WAIT), then reports its REAL
 * exit status. This is the tool that closes the loop on process.spawn. */
int ai_h_proc_wait(const ai_arg_t *a, ai_result_t *r)
{
    if (!a || !r) { return AI_E_INVAL; }
    res_begin(r);

    if (a[0].u >= 64u) { return fail(r, AI_E_INVAL); }   /* kernel's pid ceiling */

    int status = 0;
    int rc = tool_wait((int)a[0].u, &status);
    if (rc < 0) {
        out_str(r, "no such child pid ");
        out_u64(r, a[0].u);
        return fail(r, AI_E_NOENT);
    }
    out_str(r, "pid=");
    out_u64(r, a[0].u);
    out_str(r, " exit=");
    out_u64(r, (uint64_t)status);
    return AI_E_OK;
}

/* ================ the two listing tools ======================================
 * system.inspect and workspace.list each render a kernel-produced ARRAY into one
 * bounded string, and they share a hazard the single-value tools above do not
 * have: out_ch() silently drops bytes once the string is full, so a naive loop
 * would hand the model a list that looks complete and is not. The discipline both
 * follow:
 *
 *   1. build the next item into g_item FIRST, so its exact length is known;
 *   2. emit it only if it fits with NOTE_RESERVE bytes still spare;
 *   3. otherwise stop ON AN ITEM BOUNDARY and report exactly how many were left
 *      out — a short list that says it is short, never a short list pretending.
 *
 * Both staging buffers are static, not stack: the ring-3 stack is two pages
 * (kernel/proc/spawn.c) and this service is one loop calling one handler at a
 * time (user/ai_service.c), the same reasoning that file already uses for its own
 * frame buffers. No allocator exists here.
 */
#define NOTE_RESERVE 48u
static ai_result_t g_item;

/* Little-endian field reads, byte at a time: the decode then assumes nothing about
 * the staging buffer's alignment and needs no kernel header in ring 3. */
static uint64_t rd_u64(const uint8_t *p)
{
    uint64_t v = 0u;
    for (int i = 7; i >= 0; i--) { v = (v << 8) | (uint64_t)p[i]; }
    return v;
}

static uint32_t rd_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* Append `s`, replacing any byte the wire schema forbids. The kernel's own strings
 * (a process name, a FAT 8.3 name) are near-certainly printable, but a process name
 * is a copy of a spawn path that CAME FROM userspace, so "it will be ASCII" is an
 * assumption about attacker-influenced data. Enforced, not assumed. */
static void out_ascii(ai_result_t *r, const char *s, uint32_t max)
{
    for (uint32_t i = 0; i < max && s[i]; i++) {
        char c = s[i];
        out_ch(r, (c >= 0x20 && c <= 0x7E) ? c : '.');
    }
}

/* Emit the item staged in g_item, but only if it fits with NOTE_RESERVE bytes still
 * spare for the truncation notes. 0 means "it did not fit" — the caller's signal to
 * stop on this boundary and count what is left. */
static int out_item(ai_result_t *r)
{
    if (out_room(r) < g_item.n_out + NOTE_RESERVE) { return 0; }
    out_str(r, g_item.out);
    return 1;
}

/* ---- system.inspect ---------------------------------------------------------
 * The REAL process table, via SYS_PROC_STAT: per process its pid, the state
 * DERIVED from its actual thread states, live/total threads, summed preemption
 * ticks, and the capability bitmask it genuinely holds. Every number was measured
 * by the kernel (kernel/proc/procstat.c); none is interpolated. A process the
 * preemption timer has never interrupted reports ticks=0 — the truth, not a gap
 * filled in.
 *
 * SCOPE, stated in the output and in the registry summary: syscall.c's table is
 * populated by sys_spawn, so it holds the processes RING 3 started. The kernel
 * launches /INIT.ELF itself (kernel_main.c) and never registers it, so INIT is
 * absent. Saying "procs=1" unqualified would let a model conclude this machine
 * runs one process; the count is therefore labelled with what it counts.
 * ponytail: labelling, not a boot-path change. Upgrade path = an exported
 * registration call so kernel_main can enrol INIT; that edits the boot sequence
 * for a reporting feature, which is not a Phase 7 trade.
 *
 * The record layout is duplicated as literal offsets for the same reason the
 * syscall numbers at the top of this file are: ring 3 links no kernel headers.
 * procstat.h's _Static_assert plus the offsetof() checks in
 * tests/kernel/test_procstat.c are what make the duplication safe — change the
 * struct and the host test fails before this reader can misread a byte. */
#define REC_SIZE      56u
#define REC_MAX        8u
#define REC_OFF_TICKS  8u
#define REC_OFF_CAPS  16u
#define REC_OFF_LIVE  24u
#define REC_OFF_STATE 32u
#define REC_OFF_TOTAL 36u
#define REC_OFF_NAME  40u
#define REC_NAME_MAX  16u

static uint8_t g_recs[REC_MAX * REC_SIZE];

/* PROC_STATE_* (kernel/proc/procstat.h), whose numeric values are ABI and are
 * pinned to exactly these by tests/kernel/test_procstat.c. */
static const char *state_tag(uint32_t s)
{
    switch (s) {
    case 0u: return "new";       /* EMPTY: created, no thread linked yet */
    case 1u: return "run";
    case 2u: return "ready";
    case 3u: return "blocked";
    case 4u: return "zombie";
    default: return "?";         /* a state this build does not know: never guessed */
    }
}

int ai_h_sys_inspect(const ai_arg_t *a, ai_result_t *r)
{
    (void)a;
    if (!r) { return AI_E_INVAL; }
    res_begin(r);

    int64_t got = sc(SC_PROC_STAT, (uint64_t)(uintptr_t)g_recs, sizeof(g_recs), 0);
    if (got < 0) { return fail(r, errno_to_ai(got)); }

    uint32_t n = (uint32_t)((uint64_t)got / REC_SIZE);
    out_str(r, "procs=");
    out_u64(r, n);
    if (n == 0u) {
        out_str(r, " (ring3-spawned; the kernel-launched root is not in this table)");
        return AI_E_OK;
    }
    out_str(r, " (ring3-spawned)");

    uint32_t shown = 0u;
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *p = &g_recs[i * REC_SIZE];
        res_begin(&g_item);
        out_str(&g_item, shown ? "; pid=" : " pid=");
        out_u64(&g_item, rd_u64(p));                        /* offset 0 */
        out_ch(&g_item, ' ');
        if (p[REC_OFF_NAME] == 0) { out_str(&g_item, "(unnamed)"); }
        else { out_ascii(&g_item, (const char *)&p[REC_OFF_NAME], REC_NAME_MAX); }
        out_ch(&g_item, ' ');
        out_str(&g_item, state_tag(rd_u32(&p[REC_OFF_STATE])));
        out_str(&g_item, " thr=");
        out_u64(&g_item, rd_u64(&p[REC_OFF_LIVE]));
        out_ch(&g_item, '/');
        out_u64(&g_item, rd_u32(&p[REC_OFF_TOTAL]));
        out_str(&g_item, " ticks=");
        out_u64(&g_item, rd_u64(&p[REC_OFF_TICKS]));
        out_str(&g_item, " caps=");
        out_u64(&g_item, rd_u64(&p[REC_OFF_CAPS]));
        if (!out_item(r)) { break; }
        shown++;
    }
    if (shown < n) {
        out_str(r, " [+");
        out_u64(r, n - shown);
        out_str(r, " not shown]");
    }
    /* The staging array is a REPORTED ceiling, never a silent one: if the kernel
     * filled every slot there may be processes it had no room to describe. */
    if (n == REC_MAX) { out_str(r, " [table full: more may exist]"); }
    return AI_E_OK;
}

/* ---- process.poll: U64 pid --------------------------------------------------
 * The NON-BLOCKING companion to process.wait. process.wait blocks until the
 * child exits, so an agent that spawns a build cannot both wait for it and keep
 * working; poll answers "is pid still running?" from the SAME real process table
 * system.inspect reads (SC_PROC_STAT) and returns at once. It never reaps — the
 * exit CODE still comes from process.wait, which returns immediately for a child
 * that has already exited.
 * ponytail: liveness from SC_PROC_STAT, no new syscall; one-call exit-code
 * polling would need a non-reaping peek syscall — add that only if an agent ever
 * needs the code without the wait. Shares g_recs with system.inspect: the service
 * runs one handler at a time (user/ai_service.c), same reasoning as g_item. */
int ai_h_proc_poll(const ai_arg_t *a, ai_result_t *r)
{
    if (!a || !r) { return AI_E_INVAL; }
    res_begin(r);
    if (a[0].u >= 64u) { return fail(r, AI_E_INVAL); }   /* kernel's pid ceiling */

    int64_t got = sc(SC_PROC_STAT, (uint64_t)(uintptr_t)g_recs, sizeof(g_recs), 0);
    if (got < 0) { return fail(r, errno_to_ai(got)); }

    uint32_t n = (uint32_t)((uint64_t)got / REC_SIZE);
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *p = &g_recs[i * REC_SIZE];
        if (rd_u64(p) != a[0].u) { continue; }           /* pid at offset 0 */
        uint32_t st = rd_u32(&p[REC_OFF_STATE]);
        out_str(r, "pid=");
        out_u64(r, a[0].u);
        out_ch(r, ' ');
        out_str(r, state_tag(st));
        /* zombie (4) = exited but not yet reaped; anything else = still alive */
        out_str(r, st == 4u ? " exited (call process.wait for its status)"
                            : " running");
        return AI_E_OK;
    }
    /* Not in the returned table. If the kernel filled every slot the pid may be
     * live but past the window — say so, never guess "reaped". Otherwise it is
     * genuinely gone (exited+reaped) or was never a child of this service. */
    out_str(r, "pid=");
    out_u64(r, a[0].u);
    out_str(r, (n == REC_MAX) ? " status unknown (table full: past the reported window)"
                              : " not running (reaped or never a child)");
    return AI_E_OK;
}

/* ---- workspace.list ---------------------------------------------------------
 * The REAL contents of the workspace root, via SYS_DIR_LIST: the names the FAT16
 * directory actually holds, in the order the volume stores them. The kernel returns
 * them NUL-separated ("NAME\0NAME\0...") and returns the BYTE count, and it never
 * emits a partial name (kernel/arch/x86_64/cpu/syscall.c: dirlist_append), so a
 * name that appears here is a name that is really on the disk.
 *
 * Sizes are deliberately absent: fs.read/fs.exists already report per-file facts
 * from the file itself, and a second source for the same number is a second thing
 * that can be wrong. One source of truth, per SYS_DIR_LIST's own ABI note.
 *
 * The path is the mount root because that is where "where am I working" starts;
 * ws_list reports the root's own names (subdirectories are reachable by path via
 * fs.mkdir/fs.read/fs.write, just not walked recursively here).
 *
 * WORKSPACE / CWD (§3): the answer to "where am I working" is the `root=` field
 * below, and it is printed from the very byte string handed to SC_DIR_LIST — so it
 * is a report of the directory that was really read, not a claim about one. That is
 * the whole reason the host never states a working directory: it asks. When a later
 * phase gives the OS a settable cwd, this literal becomes that value and the report
 * follows it for free; the tool's zero-argument shape does not change. */
#define NAMES_MAX     512u
#define NAME_83_MAX    13u        /* "NAME.EXT" + NUL: the longest FAT16 8.3 entry */

static char g_names[NAMES_MAX];

int ai_h_ws_list(const ai_arg_t *a, ai_result_t *r)
{
    (void)a;
    if (!r) { return AI_E_INVAL; }
    res_begin(r);

    static const char root[] = "/";
    int64_t got = sc(SC_DIR_LIST, (uint64_t)(uintptr_t)root,
                     (uint64_t)(uintptr_t)g_names, sizeof(g_names));
    if (got < 0) { return fail(r, errno_to_ai(got)); }

    uint32_t used = (uint32_t)((uint64_t)got > NAMES_MAX ? NAMES_MAX : (uint64_t)got);

    /* Count first, so "+K not shown" below is exact rather than a guess. A name is
     * one NUL-terminated run; a trailing byte with no NUL would be a kernel that
     * broke its own contract, so it is counted as nothing and the leftover shows up
     * as the incompleteness note. */
    uint32_t total = 0u;
    for (uint32_t i = 0; i < used; i++) {
        if (g_names[i] == '\0') { total++; }
    }

    out_str(r, "root=");
    out_str(r, root);                 /* the path SC_DIR_LIST really read, verbatim */
    out_str(r, " entries=");
    out_u64(r, total);
    if (total == 0u) {
        /* A genuinely empty directory, distinguished at the syscall from "could not
         * read" (-EIO) and "not a directory" (-EINVAL), both of which failed above. */
        out_str(r, " (the workspace root is empty)");
        return AI_E_OK;
    }

    uint32_t shown = 0u, off = 0u;
    while (off < used && shown < total) {
        const char *name = &g_names[off];
        uint32_t len = 0u;
        while (off + len < used && g_names[off + len] != '\0') { len++; }
        if (off + len >= used) { break; }        /* unterminated tail: emit nothing */
        res_begin(&g_item);
        out_ch(&g_item, ' ');
        out_ascii(&g_item, name, len);
        if (!out_item(r)) { break; }
        shown++;
        off += len + 1u;
    }
    if (shown < total) {
        out_str(r, " [+");
        out_u64(r, total - shown);
        out_str(r, " not shown]");
    }
    /* The staging buffer is a REPORTED ceiling: if fewer than one maximal 8.3 entry
     * of room was left, the kernel may have stopped early and this listing is not
     * provably complete. Said out loud rather than presented as the whole directory. */
    if (used + NAME_83_MAX > NAMES_MAX) {
        out_str(r, " [buf full: may be incomplete]");
    }
    return AI_E_OK;
}

/* ---- fs.glob: PATH dir, STR pattern -----------------------------------------
 * Lists the names in `dir` (one level, like workspace.list) that match a glob
 * pattern. Only '*' (any run, incl. empty) and '?' (exactly one byte) are
 * special; matching is ASCII case-insensitive because FAT16 stores names
 * upper-case while a model naturally types "*.c". No recursion: a subdirectory's
 * contents are reached by globbing that subdirectory's own path. Read-only — the
 * one syscall is SYS_DIR_LIST (CAP_FS_READ), the same source workspace.list uses,
 * so a name shown here is a name the kernel really returned, filtered, never
 * invented. Reuses g_names + the out_item staging loop so it truncates and counts
 * exactly like workspace.list. */
static char glob_fold(char c) { return (c >= 'a' && c <= 'z') ? (char)(c - 32) : c; }

/* Iterative wildcard match with '*' backtracking (no recursion, no allocation). */
static int glob_match(const char *pat, const char *nm)
{
    const char *star = 0, *ss = 0;
    while (*nm) {
        if (*pat == '?' || (*pat && glob_fold(*pat) == glob_fold(*nm))) {
            pat++; nm++;
        } else if (*pat == '*') {
            star = pat++; ss = nm;          /* '*' may still swallow more */
        } else if (star) {
            pat = star + 1; nm = ++ss;      /* backtrack: let '*' eat one more */
        } else {
            return 0;
        }
    }
    while (*pat == '*') { pat++; }
    return *pat == 0;
}

int ai_h_fs_glob(const ai_arg_t *a, ai_result_t *r)
{
    if (!a || !r) { return AI_E_INVAL; }
    res_begin(r);

    /* DIR is a STR, not a PATH, on purpose: "/" (the workspace root, the common
     * case) has no representation in the PATH grammar — ai_path_valid needs a
     * name component — so a PATH arg could never carry it. Instead the handler
     * validates: root passes as-is; any other value must clear path_guard, which
     * is exactly ai_path_valid + the /AI_KEY.BIN & journal denials the PATH args
     * get. So a subdir string is held to the same bar, and root is also reachable. */
    const char *dir = a[0].s;
    if (!(dir[0] == '/' && dir[1] == 0)) {
        int guard = path_guard(dir);
        if (guard != AI_E_OK) { return fail(r, guard); }
    }
    const char *pat = a[1].s;
    if (!pat || pat[0] == 0) { return fail(r, AI_E_INVAL); }

    int64_t got = sc(SC_DIR_LIST, (uint64_t)(uintptr_t)dir,
                     (uint64_t)(uintptr_t)g_names, sizeof(g_names));
    if (got < 0) { return fail(r, errno_to_ai(got)); }
    uint32_t used = (uint32_t)((uint64_t)got > NAMES_MAX ? NAMES_MAX : (uint64_t)got);

    /* count matches first so "+K not shown" is exact, not a guess */
    uint32_t total = 0u, off = 0u;
    while (off < used) {
        uint32_t len = 0u;
        while (off + len < used && g_names[off + len] != '\0') { len++; }
        if (off + len >= used) { break; }        /* unterminated tail: stop */
        if (glob_match(pat, &g_names[off])) { total++; }
        off += len + 1u;
    }

    out_str(r, "dir=");
    out_str(r, dir);
    out_str(r, " matches=");
    out_u64(r, total);
    if (total == 0u) { out_str(r, " (no names match)"); return AI_E_OK; }

    uint32_t shown = 0u; off = 0u;
    while (off < used && shown < total) {
        uint32_t len = 0u;
        while (off + len < used && g_names[off + len] != '\0') { len++; }
        if (off + len >= used) { break; }
        if (glob_match(pat, &g_names[off])) {
            res_begin(&g_item);
            out_ch(&g_item, ' ');
            out_ascii(&g_item, &g_names[off], len);
            if (!out_item(r)) { break; }
            shown++;
        }
        off += len + 1u;
    }
    if (shown < total) {
        out_str(r, " [+"); out_u64(r, total - shown); out_str(r, " not shown]");
    }
    if (used + NAME_83_MAX > NAMES_MAX) {
        out_str(r, " [buf full: may be incomplete]");
    }
    return AI_E_OK;
}

/* ---- fs.grep: PATH file, STR needle, U64 start ------------------------------
 * Substring search (NOT regex — YAGNI until a real need shows it falls short)
 * over a file's lines. Reports each matching line as " L<n>: <text>" from the
 * `start`-th match (0-based), then "[matches START..SHOWN of TOTAL]" so the model
 * pages many matches the way fs.read pages bytes: advance `start` by SHOWN until
 * START == TOTAL. Non-text bytes in a shown line become '.' (fs.read's filter) and
 * the result buffer's own AI_STR_MAX cap truncates a very long line. Read-only:
 * the whole file (<= VFS 8192B) is read once via internal_read into g_read_buf
 * (shared with fs.read; tools run one at a time), so a match is grepped from the
 * file's real bytes, never fabricated. */
static int line_has(const uint8_t *buf, uint32_t s, uint32_t e,
                    const char *needle, uint32_t nlen)
{
    if (nlen == 0u || e < s || e - s < nlen) { return 0; }
    for (uint32_t i = s; i + nlen <= e; i++) {
        uint32_t j = 0u;
        while (j < nlen && buf[i + j] == (uint8_t)needle[j]) { j++; }
        if (j == nlen) { return 1; }
    }
    return 0;
}

int ai_h_fs_grep(const ai_arg_t *a, ai_result_t *r)
{
    if (!a || !r) { return AI_E_INVAL; }
    res_begin(r);

    int guard = path_guard(a[0].s);
    if (guard != AI_E_OK) { return fail(r, guard); }
    const char *needle = a[1].s;
    uint32_t nlen = a[1].len;
    if (!needle || nlen == 0u) { return fail(r, AI_E_INVAL); }

    uint32_t total = 0u;
    int e = internal_read(a[0].s, g_read_buf, READ_FILE_MAX, &total);
    if (e != AI_E_OK) { return fail(r, e); }

    uint64_t start = a[2].u;

    /* pass 1: count ALL matching lines, so TOTAL is honest regardless of paging.
     * A line is [ls, i) split on '\n'; the final byte-run (no trailing \n) counts. */
    uint32_t nmatch = 0u, ls = 0u;
    for (uint32_t i = 0u; i <= total; i++) {
        if (i == total || g_read_buf[i] == '\n') {
            if (i > ls && line_has(g_read_buf, ls, i, needle, nlen)) { nmatch++; }
            ls = i + 1u;
        }
    }

    out_str(r, "file="); out_str(r, a[0].s);
    out_str(r, " matches="); out_u64(r, nmatch);
    if (nmatch == 0u) { out_str(r, " (needle not found)"); return AI_E_OK; }

    /* pass 2: emit matches [start ..] that still fit; stop cleanly on a boundary */
    uint32_t idx = 0u, shown = 0u, lineno = 0u;
    ls = 0u;
    for (uint32_t i = 0u; i <= total; i++) {
        if (i == total || g_read_buf[i] == '\n') {
            lineno++;
            if (i > ls && line_has(g_read_buf, ls, i, needle, nlen)) {
                if ((uint64_t)idx >= start) {
                    res_begin(&g_item);
                    out_ch(&g_item, ' '); out_ch(&g_item, 'L');
                    out_u64(&g_item, lineno); out_str(&g_item, ": ");
                    for (uint32_t k = ls; k < i; k++) {
                        uint8_t c = g_read_buf[k];
                        out_ch(&g_item, (c >= 0x20u && c <= 0x7Eu) ? (char)c : '.');
                    }
                    if (!out_item(r)) { break; }   /* full: tail reports what's left */
                    shown++;
                }
                idx++;
            }
            ls = i + 1u;
        }
    }

    uint32_t sfrom = (start > (uint64_t)nmatch) ? nmatch : (uint32_t)start;
    out_str(r, " [matches "); out_u64(r, sfrom);
    out_str(r, "..");         out_u64(r, sfrom + shown);
    out_str(r, " of ");       out_u64(r, nmatch);
    out_ch(r, ']');
    return AI_E_OK;
}


/* ================ the software-engineering foundation ========================
 * project.detect / project.deps, §4's "ecosystem-independent" requirement taken
 * literally: SUTRA holds NO table of package managers, build systems or project
 * layouts, and guesses nothing from file extensions. A project says what it is, in
 * a file it owns — /SUTRA.PRJ, `key=value` per line — and these tools report what
 * that file really says. Adding a language to the world therefore needs no change
 * here, which is the whole point; a marker table (`package.json -> node`) would be
 * exactly the hardcoded ecosystem knowledge the mandate forbids.
 *
 * TRUST: the manifest is external content, so it gets the treatment external
 * content gets. Values are quoted, never obeyed: every key is emitted as
 * `declared_*` so a result read on its own cannot pass a project's claim off as a
 * fact SUTRA verified, and every byte is sanitized to the wire's printable ASCII
 * (out_ascii) instead of being trusted to be clean. Nothing in the file selects a
 * tool, a capability or a path for anything to act on.
 *
 * Build/test execution is deliberately narrow: a project may declare a root-level
 * ELF (`build=/BUILD.ELF` or `test=/TEST.ELF`), and the typed handlers below run it
 * through the existing process.spawn/process.wait ABI. There is still no shell,
 * PATH lookup, argument parsing, output redirection, or in-OS compiler; the model
 * receives the child's real exit status rather than a fabricated success.
 *
 * ponytail: one read of the first PRJ_MAX bytes, reported when it truncates. No
 * incremental parse, no line limit, no continuation syntax — upgrade path is a
 * larger buffer if a real manifest ever outgrows this one, which the note makes
 * visible instead of silent. */
#define PRJ_PATH   "/SUTRA.PRJ"
#define PRJ_MAX    480u

static char g_prj[PRJ_MAX + 1];

/* Load the manifest. AI_E_OK and *n = bytes read, or the real VFS reason. */
static int prj_load(uint32_t *n)
{
    *n = 0u;
    int64_t fd = sc(SC_FILE_OPEN, (uint64_t)(uintptr_t)PRJ_PATH, O_RDONLY, 0);
    if (fd < 0) { return vfs_to_ai(fd); }
    int64_t got = sc(SC_FILE_READ, (uint64_t)fd, (uint64_t)(uintptr_t)g_prj, PRJ_MAX);
    int64_t cl  = sc(SC_FILE_CLOSE, (uint64_t)fd, 0, 0);
    if (got < 0) { return vfs_to_ai(got); }
    if (cl  < 0) { return vfs_to_ai(cl); }        /* a failed close is not a success */
    *n = (uint32_t)got;
    g_prj[*n] = 0;
    return AI_E_OK;
}

/* The value `key` is declared with, or 0 if this manifest does not declare it.
 * A line is scanned whole and only its own leading `key=` matches, so a '=' inside
 * a value can never be read as a second key. Trailing blanks are dropped: they are
 * never part of what the project meant. */
static const char *prj_get(uint32_t n, const char *key, uint32_t *len)
{
    uint32_t i = 0u;
    *len = 0u;
    while (i < n) {
        uint32_t ls = i, le;
        while (i < n && g_prj[i] != '\n' && g_prj[i] != '\r') { i++; }
        le = i;
        while (i < n && (g_prj[i] == '\n' || g_prj[i] == '\r')) { i++; }

        uint32_t k = 0u;
        while (key[k] != 0 && ls + k < le && g_prj[ls + k] == key[k]) { k++; }
        if (key[k] != 0 || ls + k >= le || g_prj[ls + k] != '=') { continue; }

        uint32_t vs = ls + k + 1u;
        while (le > vs && (g_prj[le - 1u] == ' ' || g_prj[le - 1u] == '\t')) { le--; }
        if (le <= vs) { continue; }                /* declared empty = not declared */
        *len = le - vs;
        return &g_prj[vs];
    }
    return 0;
}

/* Quote a manifest value into the result: sanitized to the wire's ASCII, and cut on
 * a reported boundary rather than silently, keeping NOTE_RESERVE bytes for the note.
 * Returns how many bytes it could NOT show, so the caller can say so. */
static uint32_t prj_val(ai_result_t *r, const char *v, uint32_t vl)
{
    uint32_t room = out_room(r);
    room = (room > NOTE_RESERVE) ? room - NOTE_RESERVE : 0u;
    if (vl <= room) { out_ascii(r, v, vl); return 0u; }
    out_ascii(r, v, room);
    return vl - room;
}

/* `declared_<key>=<value quoted from the file>`; returns bytes not shown. */
static uint32_t prj_emit(ai_result_t *r, uint32_t n, const char *key)
{
    uint32_t vl = 0u;
    const char *v = prj_get(n, key, &vl);
    if (!v) { return 0u; }
    out_str(r, " declared_");
    out_str(r, key);
    out_ch(r, '=');
    return prj_val(r, v, vl);
}

/* Shared opening move: read the manifest, or explain why there is nothing to read.
 * "No manifest" is AI_E_NOENT with the path named — an answer a model can act on
 * (write one) rather than a shrug. */
static int prj_begin(ai_result_t *r, uint32_t *n)
{
    int e = prj_load(n);
    if (e != AI_E_OK) {
        out_str(r, e == AI_E_NOENT
                   ? "no " PRJ_PATH " in the workspace root: this workspace declares "
                     "no project (workspace.list shows what is really there)"
                   : "could not read " PRJ_PATH);
        return fail(r, e);
    }
    return AI_E_OK;
}

/* Report a value this tool had to cut, or a manifest longer than one read. Both are
 * ceilings of THIS tool, so they are stated rather than left to look like the whole
 * truth. */
static void prj_notes(ai_result_t *r, uint32_t n, uint32_t dropped)
{
    if (dropped) {
        out_str(r, " [+");
        out_u64(r, dropped);
        out_str(r, " byte(s) not shown]");
    }
    if (n >= PRJ_MAX) {
        out_str(r, " [read first ");
        out_u64(r, PRJ_MAX);
        out_str(r, " bytes only]");
    }
}

/* ---- project.detect ---------------------------------------------------------- */
int ai_h_proj_detect(const ai_arg_t *a, ai_result_t *r)
{
    uint32_t n = 0u, dropped = 0u;
    (void)a;
    if (!r) { return AI_E_INVAL; }
    res_begin(r);
    if (prj_begin(r, &n) != AI_E_OK) { return r->err; }

    out_str(r, "manifest=" PRJ_PATH);
    dropped += prj_emit(r, n, "name");
    dropped += prj_emit(r, n, "type");
    dropped += prj_emit(r, n, "build");
    dropped += prj_emit(r, n, "test");
    prj_notes(r, n, dropped);
    return AI_E_OK;
}

/* ---- project.deps -----------------------------------------------------------
 * Reported verbatim and NOT resolved: no package manager exists, so naming a
 * dependency is all SUTRA can honestly do with it. Nothing here knows what any of
 * these names mean, which is the requirement. */
int ai_h_proj_deps(const ai_arg_t *a, ai_result_t *r)
{
    uint32_t n = 0u, vl = 0u, dropped;
    const char *v;
    (void)a;
    if (!r) { return AI_E_INVAL; }
    res_begin(r);
    if (prj_begin(r, &n) != AI_E_OK) { return r->err; }

    v = prj_get(n, "deps", &vl);
    if (!v) {
        out_str(r, PRJ_PATH " declares no deps= line");
        return fail(r, AI_E_NOENT);
    }
    out_str(r, "declared_deps=");
    dropped = prj_val(r, v, vl);
    out_str(r, " (quoted, not resolved: no package manager exists)");
    prj_notes(r, n, dropped);
    return AI_E_OK;
}

/* ---- manifest-declared build/test execution -------------------------------
 * Phase 4 deliberately does not add a shell. The project manifest supplies a
 * root-level ELF path, and the kernel's existing capability-checked spawn/wait
 * ABI executes exactly that file with no command parsing, arguments, PATH lookup,
 * redirection, or host escape. The selector is intentionally only a label
 * ("default" or "manifest"); it never becomes an executable string. */
static int selector_ok(const ai_arg_t *a)
{
    const char *s = a[0].s;
    if (!s || a[0].len == 0u) { return 0; }
    if ((a[0].len == 7u && s[0] == 'd' && s[1] == 'e' && s[2] == 'f' &&
         s[3] == 'a' && s[4] == 'u' && s[5] == 'l' && s[6] == 't') ||
        (a[0].len == 8u && s[0] == 'm' && s[1] == 'a' && s[2] == 'n' &&
         s[3] == 'i' && s[4] == 'f' && s[5] == 'e' && s[6] == 's' &&
         s[7] == 't')) {
        return 1;
    }
    return 0;
}

static int manifest_path(uint32_t n, const char *key, char *out, uint32_t cap)
{
    uint32_t len = 0u;
    const char *value = prj_get(n, key, &len);
    if (!value) { return AI_E_NOENT; }
    if (len < 5u || len >= cap || value[0] != '/' ||
        value[len - 4u] != '.' || value[len - 3u] != 'E' ||
        value[len - 2u] != 'L' || value[len - 1u] != 'F') {
        return AI_E_INVAL;
    }
    for (uint32_t i = 0u; i < len; i++) {
        uint8_t c = (uint8_t)value[i];
        if (c < 0x21u || c > 0x7Eu || (i > 0u && c == '/')) {
            return AI_E_INVAL;
        }
        out[i] = (char)c;
    }
    out[len] = 0;
    return AI_E_OK;
}

static int run_manifest_program(const ai_arg_t *a, ai_result_t *r,
                                const char *key, const char *kind)
{
    uint32_t n = 0u;
    char path[32];
    int e;
    if (!a || !r) { return AI_E_INVAL; }
    res_begin(r);
    if (!selector_ok(a)) {
        out_str(r, "selector must be exactly 'default' or 'manifest'; it is not a command");
        return fail(r, AI_E_INVAL);
    }
    e = prj_begin(r, &n);
    if (e != AI_E_OK) { return e; }
    e = manifest_path(n, key, path, sizeof(path));
    if (e != AI_E_OK) {
        out_str(r, "manifest ");
        out_str(r, key);
        out_str(r, "= must be a root-level ELF path");
        return fail(r, e);
    }

    int pid = tool_exec(path);
    if (pid < 0) {
        out_str(r, kind);
        out_str(r, " spawn failed for ");
        out_str(r, path);
        return fail(r, AI_E_NOENT);
    }
    int status = 0;
    int waited = tool_wait(pid, &status);
    if (waited < 0) {
        out_str(r, kind);
        out_str(r, " wait failed for pid ");
        out_u64(r, (uint64_t)pid);
        return fail(r, AI_E_IO);
    }
    out_str(r, "result=");
    out_str(r, kind);
    out_str(r, " path=");
    out_str(r, path);
    out_str(r, " pid=");
    out_u64(r, (uint64_t)pid);
    out_str(r, " exit=");
    out_u64(r, (uint64_t)(uint32_t)status);
    if (status != 0) {
        out_str(r, " (program reported failure)");
        return fail(r, AI_E_VERIFY);
    }
    out_str(r, " (program reported success)");
    return AI_E_OK;
}

int ai_h_build_invoke(const ai_arg_t *a, ai_result_t *r)
{
    return run_manifest_program(a, r, "build", "build");
}

int ai_h_test_run(const ai_arg_t *a, ai_result_t *r)
{
    return run_manifest_program(a, r, "test", "test");
}

static int manifest_artifact_path(uint32_t n, const char *key,
                                  char *out, uint32_t cap)
{
    uint32_t len = 0u;
    const char *value = prj_get(n, key, &len);
    if (!value) { return AI_E_NOENT; }
    if (len < 2u || len >= cap || value[0] != '/') {
        return AI_E_INVAL;
    }
    for (uint32_t i = 0u; i < len; i++) {
        uint8_t c = (uint8_t)value[i];
        if (c < 0x21u || c > 0x7Eu || (i > 0u && c == '/')) {
            return AI_E_INVAL;
        }
        out[i] = (char)c;
    }
    out[len] = 0;
    return AI_E_OK;
}

static int emit_artifact_text(const char *path, ai_result_t *r)
{
    uint32_t len = 0u;
    int e = edit_load(path, g_edit_before, &len);
    if (e != AI_E_OK) { return fail(r, e); }
    out_str(r, "bytes=");
    out_u64(r, len);
    out_str(r, " text=");
    for (uint32_t i = 0u; i < len; i++) {
        uint8_t c = g_edit_before[i];
        if (c >= 0x20u && c <= 0x7Eu) {
            out_ch(r, (char)c);
        } else if (c == '\n') {
            out_str(r, "\\n");
        } else if (c == '\r') {
            out_str(r, "\\r");
        } else {
            out_ch(r, '.');
        }
    }
    return AI_E_OK;
}

static int manifest_artifact_tool(const ai_arg_t *a, ai_result_t *r,
                                  const char *key)
{
    uint32_t n = 0u;
    char path[AI_PATH_MAX + 1u];
    if (!a || !r) { return AI_E_INVAL; }
    res_begin(r);
    if (!selector_ok(a)) {
        out_str(r, "selector must be exactly 'default' or 'manifest'");
        return fail(r, AI_E_INVAL);
    }
    int e = prj_begin(r, &n);
    if (e != AI_E_OK) { return e; }
    e = manifest_artifact_path(n, key, path, sizeof(path));
    if (e != AI_E_OK) {
        out_str(r, "manifest ");
        out_str(r, key);
        out_str(r, "= must be a root-level artifact path");
        return fail(r, e);
    }
    return emit_artifact_text(path, r);
}

int ai_h_build_log(const ai_arg_t *a, ai_result_t *r)
{
    return manifest_artifact_tool(a, r, "build_log");
}

int ai_h_diag_capture(const ai_arg_t *a, ai_result_t *r)
{
    return manifest_artifact_tool(a, r, "diagnostics");
}

int ai_h_diag_parse(const ai_arg_t *a, ai_result_t *r)
{
    if (!a || !r) { return AI_E_INVAL; }
    res_begin(r);
    uint32_t len = 0u;
    int e = edit_load(a[0].s, g_edit_before, &len);
    if (e != AI_E_OK) { return fail(r, e); }
    uint32_t count = 0u;
    uint32_t first_start = 0u, first_end = 0u;
    uint32_t i = 0u;
    while (i < len) {
        uint32_t line_start = i;
        while (i < len && g_edit_before[i] != '\n') { i++; }
        uint32_t line_end = i;
        uint32_t c1 = line_start;
        while (c1 < line_end && g_edit_before[c1] != ':') { c1++; }
        uint32_t c2 = c1 + 1u;
        while (c2 < line_end && g_edit_before[c2] != ':') { c2++; }
        uint32_t c3 = c2 + 1u;
        while (c3 < line_end && g_edit_before[c3] != ':') { c3++; }
        if (c1 < line_end && c2 < line_end && c3 < line_end) {
            uint32_t sev = c3 + 1u;
            while (sev < line_end && g_edit_before[sev] == ' ') { sev++; }
            if ((sev + 5u <= line_end &&
                 g_edit_before[sev] == 'e' &&
                 g_edit_before[sev + 1u] == 'r' &&
                 g_edit_before[sev + 2u] == 'r' &&
                 g_edit_before[sev + 3u] == 'o' &&
                 g_edit_before[sev + 4u] == 'r') ||
                (sev + 7u <= line_end &&
                 g_edit_before[sev] == 'w' &&
                 g_edit_before[sev + 1u] == 'a' &&
                 g_edit_before[sev + 2u] == 'r' &&
                 g_edit_before[sev + 3u] == 'n' &&
                 g_edit_before[sev + 4u] == 'i' &&
                 g_edit_before[sev + 5u] == 'n' &&
                 g_edit_before[sev + 6u] == 'g')) {
                if (count == 0u) {
                    first_start = line_start;
                    first_end = line_end;
                }
                count++;
            }
        }
        if (i < len) { i++; }
    }
    out_str(r, "diagnostics=");
    out_u64(r, count);
    if (count != 0u) {
        out_str(r, " first=");
        out_ascii(r, (const char *)&g_edit_before[first_start],
                  first_end - first_start);
    }
    return AI_E_OK;
}

int ai_h_static_check(const ai_arg_t *a, ai_result_t *r)
{
    return run_manifest_program(a, r, "analyze", "analyze");
}

int ai_h_format_run(const ai_arg_t *a, ai_result_t *r)
{
    return run_manifest_program(a, r, "format", "format");
}

int ai_h_debug_run(const ai_arg_t *a, ai_result_t *r)
{
    return run_manifest_program(a, r, "debug", "debug");
}

int ai_h_artifact_info(const ai_arg_t *a, ai_result_t *r)
{
    if (!a || !r) { return AI_E_INVAL; }
    res_begin(r);
    out_str(r, "artifact=");
    out_str(r, a[0].s);
    out_ch(r, ' ');
    return emit_artifact_text(a[0].s, r);
}

int ai_h_diff_preview(const ai_arg_t *a, ai_result_t *r)
{
    if (!a || !r) { return AI_E_INVAL; }
    res_begin(r);
    uint32_t len = 0u;
    int e = edit_load(a[0].s, g_edit_before, &len);
    if (e != AI_E_OK) { return fail(r, e); }
    uint32_t old_match = len < a[1].len ? len : a[1].len;
    uint32_t old_at = 0u;
    while (old_at < old_match &&
           g_edit_before[old_at] == (uint8_t)a[1].s[old_at]) { old_at++; }
    if (old_at != len || old_at != a[1].len) {
        out_str(r, "diff=stale expected_text_does_not_match_current_file");
        return fail(r, AI_E_VERIFY);
    }
    uint32_t common = len < a[2].len ? len : a[2].len;
    uint32_t at = 0u;
    while (at < common && g_edit_before[at] == (uint8_t)a[2].s[at]) { at++; }
    if (at == len && at == a[2].len) {
        out_str(r, "diff=none bytes=");
        out_u64(r, len);
        return AI_E_OK;
    }
    out_str(r, "diff=changed offset=");
    out_u64(r, at);
    out_str(r, " current_bytes=");
    out_u64(r, len);
    out_str(r, " proposed_bytes=");
    out_u64(r, a[2].len);
    return AI_E_OK;
}

int ai_h_fs_mkdir(const ai_arg_t *a, ai_result_t *r)
{
    if (!a || !r) { return AI_E_INVAL; }
    res_begin(r);

    int guard = path_guard(a[0].s);
    if (guard != AI_E_OK) { return fail(r, guard); }

    int64_t rc = sc(SC_MKDIR, (uint64_t)(uintptr_t)a[0].s, 0, 0);
    if (rc < 0) {
        out_str(r, "mkdir failed path=");
        out_str(r, a[0].s);
        return fail(r, vfs_to_ai(rc));
    }
    /* VERIFY: the new directory must now list, or the create didn't take. */
    uint8_t names[16];
    int64_t got = sc(SC_DIR_LIST, (uint64_t)(uintptr_t)a[0].s,
                     (uint64_t)(uintptr_t)names, sizeof(names));
    if (got < 0) {
        out_str(r, "created but could not verify path=");
        out_str(r, a[0].s);
        return fail(r, AI_E_VERIFY);
    }
    out_str(r, "ok: created directory ");
    out_str(r, a[0].s);
    return AI_E_OK;
}

/* --- delete / rename / Recycle Bin (Phase 2) -------------------------------
 * The policy (index bookkeeping, id probing, recursive purge) lives in
 * user/recycle_bin.c; these handlers only enforce the path guard, call it, and
 * report. path_guard keeps the guarded system files (SUTRA.JRN/.BAK, AI_KEY.BIN)
 * unreachable; the kernel's own write guard on KERNEL/INIT/AI_SVC.ELF turns any
 * attempt to delete or rename them into -1 EPERM -> AI_E_DENIED here. */
int ai_h_fs_delete(const ai_arg_t *a, ai_result_t *r)
{
    if (!a || !r) { return AI_E_INVAL; }
    res_begin(r);
    int guard = path_guard(a[0].s);       /* a[1] is the reason: shown at approval, not used here */
    if (guard != AI_E_OK) { return fail(r, guard); }

    int rc = rb_delete(a[0].s);
    if (rc < 0) {
        out_str(r, "delete failed path=");
        out_str(r, a[0].s);
        return fail(r, fsmut_to_ai(rc));
    }
    out_str(r, "ok: moved to Recycle Bin (reversible with bin.restore) path=");
    out_str(r, a[0].s);
    return AI_E_OK;
}

int ai_h_fs_rename(const ai_arg_t *a, ai_result_t *r)
{
    if (!a || !r) { return AI_E_INVAL; }
    res_begin(r);
    int g0 = path_guard(a[0].s), g1 = path_guard(a[1].s);
    if (g0 != AI_E_OK) { return fail(r, g0); }
    if (g1 != AI_E_OK) { return fail(r, g1); }

    int64_t rc = sc(SC_RENAME, (uint64_t)(uintptr_t)a[0].s,
                    (uint64_t)(uintptr_t)a[1].s, 0);
    if (rc < 0) {
        out_str(r, "rename failed old=");
        out_str(r, a[0].s);
        out_str(r, " new=");
        out_str(r, a[1].s);
        return fail(r, fsmut_to_ai(rc));
    }
    out_str(r, "ok: renamed ");
    out_str(r, a[0].s);
    out_str(r, " -> ");
    out_str(r, a[1].s);
    return AI_E_OK;
}

int ai_h_bin_restore(const ai_arg_t *a, ai_result_t *r)
{
    if (!a || !r) { return AI_E_INVAL; }
    res_begin(r);                          /* binid is a Bin alias, not a workspace path */
    int rc = rb_restore(a[0].s);
    if (rc < 0) {
        out_str(r, "restore failed binid=");
        out_str(r, a[0].s);
        return fail(r, fsmut_to_ai(rc));
    }
    out_str(r, "ok: restored Bin item ");
    out_str(r, a[0].s);
    out_str(r, " to its original path");
    return AI_E_OK;
}

int ai_h_bin_empty(const ai_arg_t *a, ai_result_t *r)
{
    (void)a;
    if (!r) { return AI_E_INVAL; }
    res_begin(r);
    int rc = rb_empty();
    if (rc < 0) {
        /* Some items were freed; at least one could not be (e.g. too large for a
         * single permanent-erase pass). Those stay in the Bin, per rb_empty. */
        out_str(r, "Recycle Bin partially emptied: some items could not be erased and remain in the Bin");
        return fail(r, fsmut_to_ai(rc));
    }
    out_str(r, "ok: Recycle Bin emptied, storage reclaimed");
    return AI_E_OK;
}

int ai_h_vcs_inspect(const ai_arg_t *a, ai_result_t *r)
{
    if (!a || !r) { return AI_E_INVAL; }
    res_begin(r);
    uint8_t names[16];
    int64_t probe = sc(SC_DIR_LIST, (uint64_t)(uintptr_t)"/",
                       (uint64_t)(uintptr_t)names, sizeof(names));
    if (probe < 0) { return fail(r, errno_to_ai(probe)); }
    out_str(r, "vcs=unsupported guest_has_no_git_metadata path=");
    out_str(r, a[0].s);
    return fail(r, AI_E_UNSUPPORTED);
}

int ai_h_proc_terminate(const ai_arg_t *a, ai_result_t *r)
{
    if (!a || !r) { return AI_E_INVAL; }
    res_begin(r);
    int64_t rc = sc(SC_PROC_KILL, a[0].u, 0, 0);
    if (rc < 0) {
        out_str(r, "process_termination=refused pid=");
        out_u64(r, a[0].u);
        return fail(r, rc == -1 ? AI_E_DENIED : errno_to_ai(rc));
    }
    out_str(r, "process_termination=requested pid=");
    out_u64(r, a[0].u);
    return AI_E_OK;
}

/* ============ Phase 4.3: local .SUTRA packages ===============================
 *
 * A .SUTRA package (user/sutra_pkg.h) is ONE file in /PKG: a 52-byte header
 * (magic, version, lengths, payload SHA-256), a manifest, and the raw ELF
 * payload. There is no network and no remote index, so these handlers are
 * LOCAL ONLY and say so: pkg.discover lists a directory of packages,
 * pkg.install installs /PKG/<name>.SUTRA into /APPS after verifying the
 * payload hash, pkg.remove moves the installed entry to the Recycle Bin.
 * The web.* rows stay honestly unimplemented; the day a TCP stack exists, a
 * fetch handler lands beside these, not inside them.
 *
 * Trust rules honored here:
 *   - the manifest is untrusted DATA: only entry=/name=/version= are read,
 *     entry is validated by sutra_pkg_name_ok() before it can touch a path,
 *     and every manifest-derived string is emitted through out_ascii();
 *   - the payload hash is checked BEFORE anything is written (a mismatch
 *     touches nothing), and the installed file is re-read and re-hashed
 *     AFTER the commit (fs.write's verify discipline, chunked);
 *   - an existing /APPS/<entry> is moved to the Recycle Bin first — never
 *     silently clobbered, always reversible;
 *   - a failed verify removes the bogus installed file and says exactly what
 *     happened, including a cleanup failure if that also fails.
 *
 * Static buffers, same justification as g_item above: this service runs one
 * handler at a time and has no allocator. */
#define PKG_CHUNK_SZ 4096u
static uint8_t g_pkg_chunk[PKG_CHUNK_SZ];
static uint8_t g_pkg_manifest[SUTRA_PKG_MANIFEST_MAX + 1u];
static uint8_t g_pkg_hdr[SUTRA_PKG_HEADER_SIZE];

/* Read up to `want` bytes, looping over short reads (the kernel may split).
 * Returns AI_E_OK with *got_total set (short only at EOF), or a real mapped
 * error. */
static int pkg_read_some(int64_t fd, uint8_t *buf, uint32_t want,
                         uint32_t *got_total)
{
    uint32_t got = 0u;
    while (got < want) {
        int64_t rr = sc(SC_FILE_READ, fd, (uint64_t)(uintptr_t)(buf + got),
                        want - got);
        if (rr < 0) { return vfs_to_ai(rr); }
        if (rr == 0) { break; }                 /* EOF */
        got += (uint32_t)rr;
    }
    *got_total = got;
    return AI_E_OK;
}

/* "/<dir><name><ext>" from a validated single-component NAME. A package name
 * can never carry a separator (sutra_pkg_name_ok), so a package name can
 * never aim this path outside the intended directory. */
static int pkg_build_path(const char *name, const char *dir, const char *ext,
                          char *out, uint32_t cap)
{
    if (!sutra_pkg_name_ok(name)) { return AI_E_INVAL; }
    uint32_t n = 0u;
    for (uint32_t i = 0; dir[i]; i++) {
        if (n + 1u >= cap) { return AI_E_INVAL; }
        out[n++] = dir[i];
    }
    for (uint32_t i = 0; name[i]; i++) {
        if (n + 1u >= cap) { return AI_E_INVAL; }
        out[n++] = name[i];
    }
    for (uint32_t i = 0; ext[i]; i++) {
        if (n + 1u >= cap) { return AI_E_INVAL; }
        out[n++] = ext[i];
    }
    out[n] = 0;
    return AI_E_OK;
}

static int pkg_suffix_is_sutra(const char *name, uint32_t len)
{
    if (len <= 6u) { return 0; }
    const char *suf = name + len - 6u;           /* ".SUTRA" */
    return (suf[0] == '.' &&
            (suf[1] == 'S' || suf[1] == 's') &&
            (suf[2] == 'U' || suf[2] == 'u') &&
            (suf[3] == 'T' || suf[3] == 't') &&
            (suf[4] == 'R' || suf[4] == 'r') &&
            (suf[5] == 'A' || suf[5] == 'a'));
}

/* Open /PKG/<name>.SUTRA, validate the header, read the manifest, and extract
 * entry= (required, validated) plus name=/version= (optional, for reports).
 * On success *out_fd is left positioned at the payload and *h_out is filled.
 * On failure the reason is staged in `r`, the fd is closed, and the mapped
 * error is returned. */
static int pkg_open_manifest(const char *name, ai_result_t *r,
                             int64_t *out_fd, sutra_pkg_header_t *h_out,
                             char *ppath_out, uint32_t ppath_cap,
                             char *entry, uint32_t entry_cap,
                             char *pname, uint32_t pname_cap,
                             char *pversion, uint32_t pversion_cap)
{
    int g = pkg_build_path(name, "/PKG/", ".SUTRA", ppath_out, ppath_cap);
    if (g != AI_E_OK) { return fail(r, g); }
    int64_t fd = sc(SC_FILE_OPEN, (uint64_t)(uintptr_t)ppath_out, O_RDONLY, 0);
    if (fd < 0) {
        out_str(r, "package not found: ");
        out_str(r, ppath_out);
        return fail(r, vfs_to_ai(fd));
    }
    uint32_t got = 0u;
    int err = pkg_read_some(fd, g_pkg_hdr, SUTRA_PKG_HEADER_SIZE, &got);
    if (err != AI_E_OK) {
        (void)sc(SC_FILE_CLOSE, fd, 0, 0);
        return fail(r, err);
    }
    if (got < SUTRA_PKG_HEADER_SIZE) {
        (void)sc(SC_FILE_CLOSE, fd, 0, 0);
        out_str(r, "not a SUTRA package (shorter than the 52-byte header)");
        return fail(r, AI_E_INVAL);
    }
    int rc = sutra_pkg_parse_header(g_pkg_hdr, got, h_out);
    if (rc == -1) {
        (void)sc(SC_FILE_CLOSE, fd, 0, 0);
        out_str(r, "not a SUTRA package (magic mismatch)");
        return fail(r, AI_E_INVAL);
    }
    if (rc == -3) {
        (void)sc(SC_FILE_CLOSE, fd, 0, 0);
        out_str(r, "unsupported package version ");
        out_u64(r, rd_u32(g_pkg_hdr + 8));
        out_str(r, " (this OS reads version ");
        out_u64(r, SUTRA_PKG_VERSION);
        out_str(r, ")");
        return fail(r, AI_E_UNSUPPORTED);
    }
    if (rc != 0) {
        (void)sc(SC_FILE_CLOSE, fd, 0, 0);
        out_str(r, "package manifest/payload length out of range");
        return fail(r, AI_E_INVAL);
    }
    err = pkg_read_some(fd, g_pkg_manifest, h_out->manifest_len, &got);
    if (err != AI_E_OK) {
        (void)sc(SC_FILE_CLOSE, fd, 0, 0);
        return fail(r, err);
    }
    if (got != h_out->manifest_len) {
        (void)sc(SC_FILE_CLOSE, fd, 0, 0);
        out_str(r, "package truncated inside the manifest");
        return fail(r, AI_E_IO);
    }
    if (sutra_pkg_manifest_field((const char *)g_pkg_manifest,
                                 h_out->manifest_len, "entry",
                                 entry, entry_cap) != 0 ||
        !sutra_pkg_name_ok(entry)) {
        (void)sc(SC_FILE_CLOSE, fd, 0, 0);
        out_str(r, "package manifest has no usable entry= name");
        return fail(r, AI_E_INVAL);
    }
    /* name=/version= are report-only; absence is honest (reported as such). */
    (void)sutra_pkg_manifest_field((const char *)g_pkg_manifest,
                                   h_out->manifest_len, "name",
                                   pname, pname_cap);
    (void)sutra_pkg_manifest_field((const char *)g_pkg_manifest,
                                   h_out->manifest_len, "version",
                                   pversion, pversion_cap);
    *out_fd = fd;
    return AI_E_OK;
}

/* On an rb_delete failure, name WHICH layer failed: the raw code plus a
 * three-point probe (bin dir present? index present? source still there?).
 * An installer that just says "failed" makes the operator guess; probes let
 * it check. Runs only on the failure path. */
static void pkg_rb_diagnose(ai_result_t *r, const char *apath, int rc)
{
    out_str(r, " (rb rc=-");
    out_u64(r, (uint64_t)(-rc));
    int64_t ls = sc(SC_DIR_LIST, (uint64_t)(uintptr_t)"/BIN",
                    (uint64_t)(uintptr_t)g_pkg_hdr, sizeof(g_pkg_hdr));
    out_str(r, (ls >= 0) ? " bin=present" : " bin=ABSENT");
    int64_t idx = sc(SC_FILE_OPEN, (uint64_t)(uintptr_t)"/BIN/INDEX.TSV",
                     O_RDONLY, 0);
    if (idx >= 0) { (void)sc(SC_FILE_CLOSE, idx, 0, 0); }
    out_str(r, (idx == -2) ? " index=ABSENT"
                           : ((idx >= 0) ? " index=present" : " index=?"));
    int64_t src = sc(SC_FILE_OPEN, (uint64_t)(uintptr_t)apath, O_RDONLY, 0);
    if (src >= 0) { (void)sc(SC_FILE_CLOSE, src, 0, 0); }
    out_str(r, (src == -2) ? " src=gone" : ((src >= 0) ? " src=present"
                                                       : " src=?"));
    out_str(r, ")");
}

/* ---- pkg.install: /PKG/<name>.SUTRA -> /APPS/<entry>, hash-verified --------- */
int ai_h_pkg_install(const ai_arg_t *a, ai_result_t *r)
{
    if (!a || !r) { return AI_E_INVAL; }
    res_begin(r);

    char ppath[AI_PATH_MAX + 1u];
    char apath[AI_PATH_MAX + 1u];
    char entry[SUTRA_PKG_NAME_MAX + 8u];
    char pname[SUTRA_PKG_NAME_MAX + 1u];
    char pversion[48];
    int64_t fd = 0;
    sutra_pkg_header_t h;
    int err = pkg_open_manifest(a[0].s, r, &fd, &h, ppath, sizeof(ppath),
                                entry, sizeof(entry),
                                pname, sizeof(pname),
                                pversion, sizeof(pversion));
    if (err != AI_E_OK) { return err; }

    int g = pkg_build_path(entry, "/APPS/", "", apath, sizeof(apath));
    if (g != AI_E_OK) {
        (void)sc(SC_FILE_CLOSE, fd, 0, 0);
        return fail(r, g);
    }

    /* An existing install is moved to the Recycle Bin first — reversible,
     * never silently clobbered. */
    int replaced = 0;
    int64_t old = sc(SC_FILE_OPEN, (uint64_t)(uintptr_t)apath, O_RDONLY, 0);
    if (old >= 0) {
        (void)sc(SC_FILE_CLOSE, old, 0, 0);
        int rc = rb_delete(apath);
        if (rc < 0) {
            (void)sc(SC_FILE_CLOSE, fd, 0, 0);
            out_str(r, "previous /APPS entry could not be moved to the "
                       "Recycle Bin: ");
            out_str(r, apath);
            pkg_rb_diagnose(r, apath, rc);
            return fail(r, fsmut_to_ai(rc));
        }
        replaced = 1;
    } else if (old != -2) {                     /* -2 = ENOENT: nothing there */
        (void)sc(SC_FILE_CLOSE, fd, 0, 0);
        return fail(r, vfs_to_ai(old));
    }

    /* PASS 1: hash the whole payload BEFORE writing anything. A mismatch
     * touches nothing: no install, no clobber, no bin move. */
    sha256_ctx_t sha;
    sha256_init(&sha);
    uint32_t remaining = h.payload_len;
    while (remaining > 0u) {
        uint32_t want = (remaining < PKG_CHUNK_SZ) ? remaining : PKG_CHUNK_SZ;
        uint32_t got = 0u;
        err = pkg_read_some(fd, g_pkg_chunk, want, &got);
        if (err != AI_E_OK) {
            (void)sc(SC_FILE_CLOSE, fd, 0, 0);
            return fail(r, err);
        }
        if (got == 0u) {
            (void)sc(SC_FILE_CLOSE, fd, 0, 0);
            out_str(r, "package truncated inside the payload");
            return fail(r, AI_E_IO);
        }
        sha256_update(&sha, g_pkg_chunk, got);
        remaining -= got;
    }
    (void)sc(SC_FILE_CLOSE, fd, 0, 0);
    uint8_t digest[32];
    sha256_final(&sha, digest);
    if (!hash_equal(digest, h.payload_sha256)) {
        out_str(r, "package payload hash MISMATCH - nothing was installed");
        return fail(r, AI_E_VERIFY);
    }

    /* PASS 2: copy payload -> /APPS/<entry>. No seek syscall exists, so the
     * re-opened package is skipped past header+manifest with a bounded read. */
    fd = sc(SC_FILE_OPEN, (uint64_t)(uintptr_t)ppath, O_RDONLY, 0);
    if (fd < 0) { return fail(r, vfs_to_ai(fd)); }
    uint64_t skip = (uint64_t)SUTRA_PKG_HEADER_SIZE + h.manifest_len;
    while (skip > 0u) {
        uint32_t want = (skip < PKG_CHUNK_SZ) ? (uint32_t)skip : PKG_CHUNK_SZ;
        uint32_t got = 0u;
        err = pkg_read_some(fd, g_pkg_chunk, want, &got);
        if (err != AI_E_OK || got == 0u) {
            (void)sc(SC_FILE_CLOSE, fd, 0, 0);
            return fail(r, (err != AI_E_OK) ? err : AI_E_IO);
        }
        skip -= got;
    }
    int64_t ofd = sc(SC_FILE_OPEN, (uint64_t)(uintptr_t)apath,
                     O_CREAT | O_WRONLY, 0);
    if (ofd < 0 && ofd == -2) {
        /* A real installer creates its target directory. /APPS may not exist
         * on a fresh disk; mkdir it (EXISTS is fine — another installer won
         * the race) and retry the create. */
        int64_t md = sc(SC_MKDIR, (uint64_t)(uintptr_t)"/APPS", 0, 0);
        if (md == 0 || md == -17) {
            ofd = sc(SC_FILE_OPEN, (uint64_t)(uintptr_t)apath,
                     O_CREAT | O_WRONLY, 0);
        }
    }
    if (ofd < 0) {
        (void)sc(SC_FILE_CLOSE, fd, 0, 0);
        return fail(r, vfs_to_ai(ofd));
    }
    uint32_t copied = 0u;
    int io_err = 0;
    remaining = h.payload_len;
    while (remaining > 0u) {
        uint32_t want = (remaining < PKG_CHUNK_SZ) ? remaining : PKG_CHUNK_SZ;
        uint32_t got = 0u;
        err = pkg_read_some(fd, g_pkg_chunk, want, &got);
        if (err != AI_E_OK) { io_err = err; break; }
        if (got == 0u) { io_err = AI_E_IO; break; }
        /* The kernel caps a single write at 512 bytes and returns per-call
         * PROGRESS, not an error, on a partial write — so drain each chunk
         * with short-write-aware sub-writes instead of demanding one-shot
         * completion. */
        uint32_t written = 0u;
        while (written < got) {
            int64_t ww = sc(SC_FILE_WRITE, ofd,
                            (uint64_t)(uintptr_t)(g_pkg_chunk + written),
                            got - written);
            if (ww < 0) { io_err = vfs_to_ai(ww); break; }
            if (ww == 0) { io_err = AI_E_IO; break; }
            written += (uint32_t)ww;
        }
        if (io_err != 0) { break; }
        copied += got;
        remaining -= got;
    }
    int64_t cl = sc(SC_FILE_CLOSE, ofd, 0, 0);  /* the commit itself */
    (void)sc(SC_FILE_CLOSE, fd, 0, 0);
    if (io_err != 0 || cl < 0 || copied != h.payload_len) {
        /* An installer's first duty on failure: leave NOTHING behind that
         * fs.exists would later call a working app. Remove the partial file
         * (best-effort) and report exactly what happened. */
        int64_t urc = sc(SC_UNLINK, (uint64_t)(uintptr_t)apath, 0, 0);
        out_str(r, "install FAILED mid-write (");
        if (io_err != 0) {
            out_str(r, "io err="); out_u64(r, (uint64_t)io_err);
        } else if (cl < 0) {
            out_str(r, "close err=-"); out_u64(r, (uint64_t)(-cl));
        } else {
            out_str(r, "short: "); out_u64(r, copied);
            out_str(r, " of "); out_u64(r, h.payload_len);
        }
        out_str(r, "); partial file ");
        if (urc == 0) {
            out_str(r, "removed");
        } else {
            out_str(r, "could NOT be removed - delete ");
            out_str(r, apath);
            out_str(r, " manually");
        }
        if (replaced) {
            out_str(r, " (previous version is in the Recycle Bin)");
        }
        return fail(r, (io_err != 0) ? io_err
                                     : ((cl < 0) ? vfs_to_ai(cl) : AI_E_IO));
    }

    /* PASS 3: verify the INSTALLED bytes by re-reading and re-hashing. */
    int64_t vfd = sc(SC_FILE_OPEN, (uint64_t)(uintptr_t)apath, O_RDONLY, 0);
    if (vfd < 0) {
        out_str(r, "wrote but could not re-open to verify");
        return fail(r, AI_E_VERIFY);
    }
    sha256_init(&sha);
    uint32_t total = 0u;
    for (;;) {
        uint32_t got = 0u;
        err = pkg_read_some(vfd, g_pkg_chunk, PKG_CHUNK_SZ, &got);
        if (err != AI_E_OK) {
            (void)sc(SC_FILE_CLOSE, vfd, 0, 0);
            return fail(r, err);
        }
        if (got == 0u) { break; }
        sha256_update(&sha, g_pkg_chunk, got);
        total += got;
        if (total > h.payload_len) { break; }   /* longer than declared */
    }
    (void)sc(SC_FILE_CLOSE, vfd, 0, 0);
    sha256_final(&sha, digest);
    if (total != h.payload_len || !hash_equal(digest, h.payload_sha256)) {
        int64_t urc = sc(SC_UNLINK, (uint64_t)(uintptr_t)apath, 0, 0);
        out_str(r, "verify FAILED after write; installed file ");
        if (urc == 0) {
            out_str(r, "removed");
        } else {
            out_str(r, "could NOT be removed — delete ");
            out_str(r, apath);
            out_str(r, " manually");
        }
        if (replaced) {
            out_str(r, " (previous version is in the Recycle Bin)");
        }
        return fail(r, AI_E_VERIFY);
    }

    out_str(r, "installed name=");
    out_ascii(r, (pname[0] != 0) ? pname : a[0].s, AI_STR_MAX);
    if (pversion[0] != 0) {
        out_str(r, " version=");
        out_ascii(r, pversion, AI_STR_MAX);
    }
    out_str(r, " path=");
    out_str(r, apath);
    out_str(r, " bytes=");
    out_u64(r, h.payload_len);
    out_str(r, " sha256=verified");
    if (replaced) {
        out_str(r, " (previous version moved to the Recycle Bin)");
    }
    return AI_E_OK;
}

/* ---- pkg.remove: /APPS/<entry> -> Recycle Bin, package file kept ------------ */
int ai_h_pkg_remove(const ai_arg_t *a, ai_result_t *r)
{
    if (!a || !r) { return AI_E_INVAL; }
    res_begin(r);

    char ppath[AI_PATH_MAX + 1u];
    char apath[AI_PATH_MAX + 1u];
    char entry[SUTRA_PKG_NAME_MAX + 8u];
    char pname[SUTRA_PKG_NAME_MAX + 1u];
    char pversion[48];
    int64_t fd = 0;
    sutra_pkg_header_t h;
    int err = pkg_open_manifest(a[0].s, r, &fd, &h, ppath, sizeof(ppath),
                                entry, sizeof(entry),
                                pname, sizeof(pname),
                                pversion, sizeof(pversion));
    if (err != AI_E_OK) { return err; }
    (void)sc(SC_FILE_CLOSE, fd, 0, 0);          /* manifest only; no payload */

    int g = pkg_build_path(entry, "/APPS/", "", apath, sizeof(apath));
    if (g != AI_E_OK) { return fail(r, g); }

    int64_t chk = sc(SC_FILE_OPEN, (uint64_t)(uintptr_t)apath, O_RDONLY, 0);
    if (chk == -2) {
        out_str(r, "not installed (or already removed): ");
        out_str(r, apath);
        return fail(r, AI_E_NOENT);
    }
    if (chk < 0) { return fail(r, vfs_to_ai(chk)); }
    (void)sc(SC_FILE_CLOSE, chk, 0, 0);

    int rc = rb_delete(apath);
    if (rc < 0) {
        out_str(r, "remove failed for ");
        out_str(r, apath);
        pkg_rb_diagnose(r, apath, rc);
        return fail(r, fsmut_to_ai(rc));
    }
    out_str(r, "removed name=");
    out_ascii(r, (pname[0] != 0) ? pname : a[0].s, AI_STR_MAX);
    out_str(r, " path=");
    out_str(r, apath);
    out_str(r, " (reversible with bin.restore; package file kept in /PKG)");
    return AI_E_OK;
}

/* ---- pkg.discover: list the .SUTRA packages in a LOCAL directory ------------
 * Same listing discipline as workspace.list: count first, stage each item into
 * g_item, emit only whole items, and report exactly what was left out. A file
 * that will not parse is LISTED with its real reason, never skipped silently. */
int ai_h_pkg_discover(const ai_arg_t *a, ai_result_t *r)
{
    if (!a || !r) { return AI_E_INVAL; }
    res_begin(r);

    const char *dir = a[0].s;
    int g = path_guard(dir);
    if (g != AI_E_OK) { return fail(r, g); }

    int64_t got = sc(SC_DIR_LIST, (uint64_t)(uintptr_t)dir,
                     (uint64_t)(uintptr_t)g_names, sizeof(g_names));
    if (got < 0) { return fail(r, errno_to_ai(got)); }
    uint32_t used = (uint32_t)((uint64_t)got > NAMES_MAX
                                   ? NAMES_MAX : (uint64_t)got);

    /* Pass 1: count the *.SUTRA files (directories carry a trailing '/'). */
    uint32_t total = 0u, off = 0u;
    while (off < used) {
        const char *name = &g_names[off];
        uint32_t len = 0u;
        while (off + len < used && g_names[off + len] != '\0') { len++; }
        if (off + len >= used) { break; }
        if (name[len - 1u] != '/' && pkg_suffix_is_sutra(name, len)) {
            total++;
        }
        off += len + 1u;
    }

    out_str(r, "dir=");
    out_ascii(r, dir, AI_STR_MAX);
    out_str(r, " packages=");
    out_u64(r, total);
    if (total == 0u) {
        out_str(r, " (no .SUTRA packages here)");
        return AI_E_OK;
    }
    out_ch(r, ':');

    /* Pass 2: one staged item per package, whole items only. */
    uint32_t shown = 0u;
    off = 0u;
    while (off < used) {
        const char *name = &g_names[off];
        uint32_t len = 0u;
        while (off + len < used && g_names[off + len] != '\0') { len++; }
        if (off + len >= used) { break; }
        off += len + 1u;
        if (len == 0u || name[len - 1u] == '/' ||
            !pkg_suffix_is_sutra(name, len)) {
            continue;
        }

        /* Build "<dir>/<name>" — dir may or may not end with '/'. */
        char fp[AI_PATH_MAX + 1u];
        uint32_t n = 0u;
        for (uint32_t i = 0; dir[i] && n < AI_PATH_MAX; i++) {
            fp[n++] = dir[i];
        }
        if (n > 0u && fp[n - 1u] != '/' && n < AI_PATH_MAX) { fp[n++] = '/'; }
        for (uint32_t i = 0; i < len && n < AI_PATH_MAX; i++) {
            fp[n++] = name[i];
        }
        fp[n] = 0;

        res_begin(&g_item);
        out_str(&g_item, " file=");
        out_ascii(&g_item, fp, AI_STR_MAX);

        int64_t fd = sc(SC_FILE_OPEN, (uint64_t)(uintptr_t)fp, O_RDONLY, 0);
        if (fd >= 0) {
            sutra_pkg_header_t h;
            uint32_t hdr_got = 0u;
            if (pkg_read_some(fd, g_pkg_hdr, SUTRA_PKG_HEADER_SIZE,
                              &hdr_got) == AI_E_OK &&
                hdr_got >= SUTRA_PKG_HEADER_SIZE &&
                sutra_pkg_parse_header(g_pkg_hdr, hdr_got, &h) == 0) {
                uint32_t man_got = 0u;
                if (pkg_read_some(fd, g_pkg_manifest, h.manifest_len,
                                  &man_got) == AI_E_OK &&
                    man_got == h.manifest_len) {
                    char pname[SUTRA_PKG_NAME_MAX + 1u];
                    char pversion[48];
                    char pdesc[96];
                    if (sutra_pkg_manifest_field((const char *)g_pkg_manifest,
                                                 h.manifest_len, "name",
                                                 pname, sizeof(pname)) != 0 ||
                        pname[0] == 0) {
                        /* fall back to the file stem, honestly derived */
                        uint32_t stem = len - 6u;
                        if (stem > SUTRA_PKG_NAME_MAX) {
                            stem = SUTRA_PKG_NAME_MAX;
                        }
                        for (uint32_t i = 0; i < stem; i++) {
                            pname[i] = name[i];
                        }
                        pname[stem] = 0;
                    }
                    (void)sutra_pkg_manifest_field(
                        (const char *)g_pkg_manifest, h.manifest_len,
                        "version", pversion, sizeof(pversion));
                    if (sutra_pkg_manifest_field((const char *)g_pkg_manifest,
                                                 h.manifest_len, "description",
                                                 pdesc, sizeof(pdesc)) != 0) {
                        pdesc[0] = 0;
                    }
                    out_str(&g_item, " name=");
                    out_ascii(&g_item, pname, AI_STR_MAX);
                    if (pversion[0] != 0) {
                        out_str(&g_item, " version=");
                        out_ascii(&g_item, pversion, AI_STR_MAX);
                    }
                    if (pdesc[0] != 0) {
                        out_str(&g_item, " desc=");
                        out_ascii(&g_item, pdesc, AI_STR_MAX);
                    }
                } else {
                    out_str(&g_item, " (manifest unreadable)");
                }
            } else {
                out_str(&g_item, " (not a SUTRA package)");
            }
            (void)sc(SC_FILE_CLOSE, fd, 0, 0);
        } else {
            out_str(&g_item, " (unreadable)");
        }
        if (!out_item(r)) { break; }
        shown++;
    }

    if (shown < total) {
        out_str(r, " [+");
        out_u64(r, total - shown);
        out_str(r, " not shown]");
    }
    return AI_E_OK;
}
