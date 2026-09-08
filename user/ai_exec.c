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

/* Syscall numbers (kernel/arch/x86_64/cpu/syscall.h) and VFS open flags
 * (kernel/fs/vfs.h). Duplicated as literals because ring 3 links no kernel
 * headers; the numbers are the stable ABI, and test_capability pins them. */
#define SC_FILE_OPEN   12u
#define SC_FILE_READ   13u
#define SC_FILE_WRITE  14u
#define SC_FILE_CLOSE  15u
#define SC_PROC_STAT   19u
#define SC_DIR_LIST    20u
#define O_RDONLY       0x01u
#define O_WRONLY       0x02u
#define O_CREAT        0x04u

/* fs.read caps its payload well below AI_STR_MAX so a truncation note always
 * fits: reporting 255 bytes and silently dropping the rest is the failure mode
 * this reserve exists to prevent. */
#define READ_TEXT_MAX  200u

static inline int64_t sc(uint64_t n, uint64_t a, uint64_t b, uint64_t c)
{
    int64_t ret;
    __asm__ volatile("int $0x80" : "=a"(ret) : "a"(n), "D"(a), "S"(b), "d"(c) : "memory");
    return ret;
}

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

/* ---- result text builder (bounded by construction) ---- */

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

/* ---- fs.read: PATH, U64 max_bytes -------------------------------------------
 * The schema's string type is printable ASCII only (ai_ast.c rejects anything
 * outside 0x20..0x7E), so a byte a text file may legitimately contain — a
 * newline, a tab, any binary — cannot travel as-is. It is replaced with '.' and
 * the REAL byte count is reported alongside, so a reader can always tell that
 * substitution happened rather than being handed a doctored file quietly. */
int ai_h_fs_read(const ai_arg_t *a, ai_result_t *r)
{
    if (!a || !r) { return AI_E_INVAL; }
    res_begin(r);

    uint64_t want = a[1].u;
    if (want == 0u || want > READ_TEXT_MAX) { want = READ_TEXT_MAX; }

    int64_t fd = sc(SC_FILE_OPEN, (uint64_t)(uintptr_t)a[0].s, O_RDONLY, 0);
    if (fd < 0) { return fail(r, vfs_to_ai(fd)); }

    uint8_t buf[READ_TEXT_MAX];
    int64_t got = sc(SC_FILE_READ, (uint64_t)fd, (uint64_t)(uintptr_t)buf, want);
    int64_t cl  = sc(SC_FILE_CLOSE, (uint64_t)fd, 0, 0);
    if (got < 0) { return fail(r, vfs_to_ai(got)); }
    if (cl  < 0) { return fail(r, vfs_to_ai(cl)); }

    uint32_t subst = 0u;
    for (int64_t i = 0; i < got; i++) {
        uint8_t c = buf[i];
        if (c >= 0x20u && c <= 0x7Eu) { out_ch(r, (char)c); }
        else { out_ch(r, '.'); subst++; }
    }
    if (got == 0) { out_str(r, "(empty file)"); }
    if (subst) {
        out_str(r, " [");
        out_u64(r, subst);
        out_str(r, " non-ascii byte(s) shown as '.']");
    }
    return AI_E_OK;
}

/* ---- fs.exists: PATH --------------------------------------------------------
 * "Missing" is a real answer, not an error: only ENOENT means no. Any other
 * failure is reported as itself, so an I/O fault never reads as "absent". */
int ai_h_fs_exists(const ai_arg_t *a, ai_result_t *r)
{
    if (!a || !r) { return AI_E_INVAL; }
    res_begin(r);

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
    out_str(r, "wrote ");
    out_u64(r, len);
    out_str(r, " bytes, verified by re-read");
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
 * The path is the mount root because that is the entire workspace this filesystem
 * can express — FAT16 here is root-only (kernel/fs/vfs.h), so there is exactly one
 * directory in existence and no project layout to hardcode.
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
 * There is deliberately no build/test RUNNER here. A project that ships a runnable
 * program declares it (`build=/BUILD.ELF`) and the model runs it with the tools that
 * already exist — process.spawn then process.wait, which report a real pid and the
 * program's real exit status. A build.invoke wrapper would add no capability the OS
 * does not already have, so build.invoke and test.run stay UNIMPLEMENTED and say
 * what is genuinely missing (an in-OS toolchain, arguments, captured output).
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

