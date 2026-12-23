/*
 * user/ai_service.c  ->  /AI_SVC.ELF — the SUTRA AI Service.
 *
 * The one process that turns a frame from the host bridge into a real operation on
 * this operating system. Everything the AI is allowed to do to SUTRA passes through
 * the loop at the bottom of this file, in this order, with no shortcut past any
 * step:
 *
 *   OBSERVE   drain the REAL kernel observation ring into the Phase 6 Context
 *             engine (and map the REAL framebuffer for SUTRA Vision, if there is
 *             one) before anything is asked of the model. From then on the model's
 *             own OBSERVE step is the system.observe tool, which reads the same
 *             real ring — nothing here pre-empties it behind the model's back.
 *   PUBLISH   send HELLO + one TOOLS frame per registry entry. The list is
 *             GENERATED from ai_tools() — the OS tells the host what exists,
 *             including which tools are honestly unimplemented. Nothing here
 *             hand-writes a tool list that could drift from the code.
 *   VALIDATE  ai_decode() then ai_validate_action(). A frame that fails either is
 *             answered with an ERROR frame naming the REAL rejection reason and is
 *             never executed. There is no "run this string" path: an action can
 *             only name a registry opcode.
 *   ACT       call the registry's handler (user/ai_exec.c), which issues real
 *             syscalls. The kernel re-checks capabilities at syscall_dispatch and
 *             that check — not this process — is what authorizes anything.
 *   VERIFY    drain the ring AGAIN and report how many real kernel events the
 *             action produced, alongside the handler's real error code and output.
 *             fs.write additionally re-reads what it wrote (see ai_exec.c).
 *
 * Normal mode speaks the schema to whatever is on the far side of COM2. A
 * production SUTN request is an envelope around the native packet and invokes
 * qwen_runtime against MODEL.BF1/MODEL.IDX. An explicitly provisioned /AI.LOC
 * marker enables a separate local test mode which invokes only the bounded
 * QWENFIX.BF1 fixture and never opens COM2. That mode is labelled as fixture
 * inference below; it is not production model inference. If the bridge or the
 * production package is absent, the service reports the real reason rather than
 * pretending to serve.
 *
 * Spawned by a launcher INIT (user/ai_init.c) deliberately, NOT run as INIT: that
 * way its authority is the kernel's policy_caps_for_path("/AI_SVC.ELF") & parent
 * caps, exactly like any other SUTRA service, instead of INIT's structural CAP_ALL.
 *
 * Exit code: 77 = the host closed the session cleanly (CANCEL), or the explicit
 * local fixture completed; 33 = anything else.
 */

#include "gui.h"        /* fb_info, sys_get_fb_info, sys_mmap_fb, sys_yield, sys_exit */
#include "ai_ast.h"
#include "ai_tools.h"
#include "ai_directive.h"
#include "ai_ipc.h"     /* guest-local desktop<->service AST transport (chunked IPC) */
#include "sutra.h"
#include "qwen_runtime.h"
#include "../kernel/security/capability.h"

#define SC_AI_SEND   17u
#define SC_AI_RECV   18u
#define SC_FILE_OPEN  12u
#define SC_FILE_READ  13u
#define SC_FILE_CLOSE 15u
#define SC_UPTIME_MS  23u
#define APPROVAL_KEY_PATH "/AI_KEY.BIN"
#define APPROVAL_KEY_BYTES 32u
#define LOCAL_FIXTURE_MARKER "/AI.LOC"
#define LOCAL_FIXTURE_VALUE "LOCAL-FIXTURE-V1\n"
/* Upper bound for one native inference round-trip. A full-resident prefill on
 * a loaded CPU-only host runs well past 1h of guest uptime (the guest clock
 * advances faster than wall time under WHPX); keep a bounded 2h ceiling so a
 * slow-but-progressing prefill is not turned into a spurious timeout. */
#define NATIVE_TIMEOUT_MAX_MS 7200000u
#define GEN_TOP_K 20u
#define GEN_TEMP_Q16 39322  /* 0.6, matching the packaged generation config */

#define VERDICT_OK   77
#define VERDICT_FAIL 33

/*
 * IDLE PACING — why this exists, and why it is here and not in the kernel.
 *
 * The observation ring is 256 slots and obs_emit() fires for every syscall except
 * SYS_OBS_POLL. An unpaced `sys_ai_recv() -> 0; sys_yield();` loop therefore emits
 * TWO real events per round and spins millions of rounds between host frames: the
 * ring saturates with the service's own polling, real FILE_OPEN/PROCESS_CREATE
 * events are dropped (obs_emit drops the NEWEST event when full), and the AI's
 * observation feed degenerates into the observer watching itself. Measured before
 * this change: obs_delta=255 (a full ring, not a count) on every action, and
 * system.context reporting file_opens=0 while fs.read/fs.write really did open
 * files.
 *
 * The fix is to make fewer syscalls, not to hide events from Phase 6: the ring
 * stays exactly as truthful as before, there is simply far less self-noise in it.
 * One rdtsc-paced wait replaces ~N thousand recv/yield pairs, and sys_yield() is
 * dropped from the loop entirely — it is documented in syscall.c as a no-op hint
 * (the preemptive timer already time-slices this thread), so it bought nothing and
 * cost one observation event per round.
 *
 * Why NOT a blocking SYS_AI_RECV in the kernel (the originally planned fix):
 * `int 0x80` enters through an IDT *interrupt* gate (idt.c: IDT_GATE_INTERRUPT_64_
 * DPL3) and nothing in ring3_switch.asm re-enables IF, so interrupts are OFF for
 * the whole syscall excursion. A wait inside sys_ai_recv would hang that CPU with
 * IF=0 — the timer tick could not even advance, so a tick-based deadline would
 * never expire. Enabling IF mid-excursion instead would let the timer ISR preempt
 * a thread standing on its kernel stack, which is precisely the cooperative-vs-
 * preemptive hazard SYS_YIELD's own comment says is unreconciled. That is a
 * scheduler change (Phase 4 is closed), not a Phase 7 edit.
 * ponytail: userspace pacing, no wait-queue. Upgrade path = IRQ-driven COM2 + a
 * real sleep/wakeup in the scheduler phase; then this loop blocks and the pacing
 * constant disappears.
 *
 * Paced with the TSC because it is the only real clock ring 3 can read without a
 * syscall (a syscall to time the wait would defeat the purpose). Monotonic and
 * unprivileged; the exact frequency does not matter — this is a "don't hammer the
 * ring" throttle, not a deadline.
 */
#define POLL_GAP_TSC 20000000ull   /* ~7-10 ms at typical apparent TSC rates */

static inline uint64_t rdtsc(void)
{
    uint32_t lo, hi;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

/* Spin in USERSPACE for one pacing gap. Issues no syscall, so it adds nothing to
 * the observation ring. Volatile counter so the loop is not optimized away. */
static void idle_gap(void)
{
    const uint64_t until = rdtsc() + POLL_GAP_TSC;
    volatile uint32_t spin = 0u;
    while (rdtsc() < until) { spin++; }
    (void)spin;
}

/*
 * The service's own capability set, MIRRORING g_policy[]'s row for "/AI_SVC.ELF"
 * in kernel/security/capability.c. Used only for ai_validate_action()'s advisory
 * check, which exists to give the model an honest early reason instead of a doomed
 * syscall. If this ever drifts from the policy table the kernel still refuses the
 * syscall — a drift can make this early answer wrong, never make an unauthorized
 * action succeed.
 * ponytail: a SYS_GETCAPS syscall would delete the mirror; that is a new ABI call,
 * not a Phase 7 edit.
 */
#define SVC_CAPS (CAP_BASELINE | CAP_AI | CAP_FS_WRITE | CAP_PROC | CAP_FB)

/* user/ai_exec.c — tells the real handlers whether SUTRA Vision has a framebuffer.
 * Declared here rather than in a header: it is the single hook the service owns. */
void ai_exec_set_vision_ready(int ok);
int ai_h_sys_screen(const ai_arg_t *a, ai_result_t *r);
int ai_h_sys_context(const ai_arg_t *a, ai_result_t *r);

static inline int64_t sys_ai_send(const uint8_t *buf, uint64_t len)
{
    int64_t r;
    __asm__ volatile("int $0x80" : "=a"(r) : "a"(SC_AI_SEND), "D"(buf), "S"(len) : "memory");
    return r;
}

static inline int64_t sys_ai_recv(uint8_t *buf, uint64_t cap)
{
    int64_t r;
    __asm__ volatile("int $0x80" : "=a"(r) : "a"(SC_AI_RECV), "D"(buf), "S"(cap) : "memory");
    return r;
}

static inline uint64_t sys_uptime_ms(void)
{
    uint64_t r;
    __asm__ volatile("int $0x80" : "=a"(r)
                     : "a"(SC_UPTIME_MS)
                     : "memory");
    return r;
}

static int local_fixture_requested(void)
{
    static const char marker[] = LOCAL_FIXTURE_VALUE;
    uint8_t buf[sizeof(marker) - 1u];
    int64_t fd;
    int64_t got;
    int64_t ignored;

    __asm__ volatile("int $0x80" : "=a"(fd)
                     : "a"(SC_FILE_OPEN), "D"(LOCAL_FIXTURE_MARKER), "S"(1u)
                     : "memory");
    if (fd < 0) { return 0; }
    __asm__ volatile("int $0x80" : "=a"(got)
                     : "a"(SC_FILE_READ), "D"((uint64_t)fd),
                       "S"(buf), "d"((uint64_t)sizeof(buf))
                     : "memory");
    __asm__ volatile("int $0x80" : "=a"(ignored)
                     : "a"(SC_FILE_CLOSE), "D"((uint64_t)fd)
                     : "memory");
    if (got != (int64_t)sizeof(buf)) { return 0; }
    for (uint32_t i = 0u; i < sizeof(buf); i++) {
        if (buf[i] != (uint8_t)marker[i]) { return 0; }
    }
    return 1;
}

static void print(const char *s)
{
    int n = 0;
    while (s[n]) { n++; }
    int64_t r;
    __asm__ volatile("int $0x80" : "=a"(r) : "a"(1), "D"(1), "S"(s), "d"(n) : "memory");
    (void)r;
}

static void print_i64(int64_t v)
{
    char b[24];
    int i = 23;
    int neg = (v < 0);
    uint64_t u = neg ? (uint64_t)(-v) : (uint64_t)v;
    b[i--] = 0;
    if (u == 0u) { b[i--] = '0'; }
    while (u > 0u) { b[i--] = (char)('0' + (u % 10u)); u /= 10u; }
    if (neg) { b[i--] = '-'; }
    print(&b[i + 1]);
}

/* ---- state (static: no allocator here, and a 4 KiB frame is not stack-sized) -- */

static uint8_t     tx[AI_FRAME_MAX];
static uint8_t     rx[AI_FRAME_MAX];
static ai_ast_t    ast;
static ai_arg_t    args[AI_ARG_MAX];
static ai_result_t res;
static uint32_t    g_obs_faults = 0u;   /* sys_obs_poll copy faults: real, counted */
static uint32_t    g_contract_violations = 0u;  /* handler result != what the
                                                 * registry published: our bug,
                                                 * counted and fatal to the verdict */
static uint64_t    g_challenge;
static uint32_t    g_approval_seq;
static uint16_t    g_approval_opcode;
static uint8_t     g_approval_mac[32];
static uint8_t     g_approval_message[AI_FRAME_MAX + 8u];
static int         g_approval_valid;
static uint32_t    g_consumed_approval_seq;
static uint8_t     g_approval_key[APPROVAL_KEY_BYTES];
static int         g_approval_key_ready;
static int g_model_ready;
static int g_monitor_pending;
static uint32_t g_monitor_kind;
static uint32_t g_monitor_pid;
static uint32_t g_monitor_event_count;
static uint64_t g_monitor_data1;
static uint64_t g_monitor_data2;
static uint64_t g_monitor_last_notice_ms;
static int g_ignore_cap_probe;
/* Reply routing. A frame arrives over COM2 (the host bridge) OR over CH_AI_REQ
 * (the guest desktop). handle_frame() builds the reply and send_frame() must send
 * it back to WHERE THE REQUEST CAME FROM — otherwise a desktop prompt's answer
 * would be flung at the host bridge and lost. Set once per frame before handling. */
#define AI_XPORT_COM2 0
#define AI_XPORT_IPC  1
static int g_reply_xport = AI_XPORT_COM2;
static ai_ipc_reasm_t g_ipc_reasm;   /* desktop->service frame reassembly */
/* Set when a COM2 send returns -ENODEV: no host bridge is attached. That is the
 * NORMAL guest-desktop / VirtualBox case (the desktop talks over guest-local IPC,
 * not a host serial bridge), so the COM2-only startup handshake (HELLO/TOOLS) must
 * NOT be fatal — the service still goes resident and serves CH_AI_REQ. Stays 0 when
 * a bridge IS attached (the COM2 service test), preserving that path unchanged. */
static int g_com2_absent;
static int g_native_transport_failed;
static int g_native_cancelled;
static uint32_t g_native_active_request;
static uint8_t g_native_control[AI_FRAME_MAX];

static void arg_u64(ai_arg_t *a, uint64_t v)
{
    a->type = AI_T_U64;
    a->len  = 8u;
    a->u    = v;
}

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') { return c - '0'; }
    if (c >= 'a' && c <= 'f') { return c - 'a' + 10; }
    if (c >= 'A' && c <= 'F') { return c - 'A' + 10; }
    return -1;
}

static int parse_hex32(const char *s, uint8_t out[32])
{
    for (uint32_t i = 0u; i < 32u; i++) {
        int hi = hex_nibble(s[2u * i]);
        int lo = hex_nibble(s[2u * i + 1u]);
        if (hi < 0 || lo < 0) { return 0; }
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return s[64] == '\0';
}

static int mac_equal(const uint8_t a[32], const uint8_t b[32])
{
    uint8_t diff = 0u;
    for (uint32_t i = 0u; i < 32u; i++) { diff |= (uint8_t)(a[i] ^ b[i]); }
    return diff == 0u;
}

/* The exact bytes an operator approval is HMAC'd over: the 8-byte LE session
 * challenge followed by the raw ACTION frame being authorized. Generalized over
 * the frame buffer so it serves BOTH the external path (frame == rx, the frame
 * the host sent) and the model-proposed path (frame == g_tool_frame, the frame
 * the service encoded from the model's own <tool> directive). */
static uint32_t approval_message_buf(uint8_t *out, const uint8_t *frame, uint32_t frame_len)
{
    for (uint32_t i = 0u; i < 8u; i++) { out[i] = (uint8_t)(g_challenge >> (8u * i)); }
    for (uint32_t i = 0u; i < frame_len; i++) { out[8u + i] = frame[i]; }
    return 8u + frame_len;
}

/* Record a pending approval from a decoded APPROVAL (kind=8) frame: args are
 * [u64 seq, u64 opcode, str mac(64 hex)]. Returns 1 iff well-formed. Does NOT
 * authorize anything — approval_check() still recomputes and compares the MAC. */
static int approval_ingest(const ai_ast_t *a)
{
    if (a->n_args != 3u || a->args[0].type != AI_T_U64 ||
        a->args[1].type != AI_T_U64 || a->args[2].type != AI_T_STR ||
        a->args[2].len != 64u || !parse_hex32(a->args[2].s, g_approval_mac)) {
        return 0;
    }
    g_approval_seq    = (uint32_t)a->args[0].u;
    g_approval_opcode = (uint16_t)a->args[1].u;
    g_approval_valid  = 1;
    return 1;
}

/* The ONE approval verdict used by every mutating action, whether it arrived as
 * an external ACTION frame (frame == rx) or was proposed by the model (frame ==
 * g_tool_frame). Recomputes HMAC-SHA256 over challenge||frame and requires: key
 * provisioned, a pending approval, seq match, not already consumed (replay lock),
 * opcode match, constant-time MAC match. On success it CONSUMES the approval
 * (single use) and returns 1; otherwise 0. The model cannot forge a match and
 * cannot replay a consumed seq. */
static int approval_check(const uint8_t *frame, uint32_t frame_len,
                          uint32_t seq, uint16_t opcode)
{
    uint8_t  mac[32];
    uint32_t msg_len = approval_message_buf(g_approval_message, frame, frame_len);
    ai_hmac_sha256(g_approval_key, APPROVAL_KEY_BYTES, g_approval_message, msg_len, mac);
    if (!g_approval_key_ready || !g_approval_valid || g_approval_seq != seq ||
        g_consumed_approval_seq == seq || g_approval_opcode != opcode ||
        !mac_equal(mac, g_approval_mac)) {
        return 0;
    }
    g_approval_valid = 0;
    g_consumed_approval_seq = seq;
    return 1;
}

/* Interactive (desktop) approval verdict for a proposal awaiting over CH_AI_REQ.
 * The frame is an APPROVAL carrying the pending proposal's [u64 seq, u64 opcode]
 * and NO HMAC (two args, vs the HMAC path's three) — INIT deliberately holds no
 * /AI_KEY.BIN and cannot sign. Its authority is instead: (a) only CAP_IPC holders
 * can write CH_AI_REQ, and the model is DATA inside this service, not a process,
 * so it cannot; (b) INIT sends this only after a genuine sys_read_event click,
 * unforgeable by ring 3. Bound to this proposal's seq+opcode and single-use via
 * the SAME consumed-seq replay lock as the HMAC path.
 * ponytail: trusts INIT; a COMPROMISED INIT could forge an approval — the same
 * documented ceiling as a compromised AI_SVC. It still fully defeats a rogue
 * MODEL, which is exactly what OS change #1 secures. */
static int approval_interactive_ok(const ai_ast_t *a, uint32_t seq, uint16_t opcode)
{
    if (a->n_args != 2u || a->args[0].type != AI_T_U64 || a->args[1].type != AI_T_U64) {
        return 0;
    }
    if ((uint32_t)a->args[0].u != seq || (uint16_t)a->args[1].u != opcode) { return 0; }
    if (g_consumed_approval_seq == seq) { return 0; }   /* single-use replay lock */
    g_consumed_approval_seq = seq;
    return 1;
}

static int load_approval_key(void)
{
    char raw[APPROVAL_KEY_BYTES + 1u];
    int n = tool_read_file(APPROVAL_KEY_PATH, raw, sizeof(raw));
    if (n != (int)APPROVAL_KEY_BYTES) {
        return 0;
    }
    for (uint32_t i = 0; i < APPROVAL_KEY_BYTES; i++) {
        g_approval_key[i] = (uint8_t)raw[i];
    }
    return 1;
}

/* Seq space for model-PROPOSED actions. Kept disjoint from host REQUEST seqs
 * (which start small) by setting the high bit, so the single-use consumed-seq
 * replay lock never collides across the two approval paths. Never 0 (0 is the
 * read-only encode seq). */
static uint32_t g_proposal_seq = 0x80000000u;
static uint32_t next_proposal_seq(void)
{
    uint32_t s = g_proposal_seq++;
    if (g_proposal_seq == 0u) { g_proposal_seq = 0x80000000u; }
    return s;
}

/* Bounded await for a model-proposed mutation. ponytail: fixed userspace spin-cap
 * (the same no-blocking-syscall constraint idle_gap documents) — this is the
 * knob that sets how long an operator has to approve; raise it for a slow human,
 * or replace with a real scheduler sleep/wakeup once one is exposed to ring 3. */
#define APPROVAL_WAIT_ROUNDS 3000u   /* ~rounds * one idle_gap (~7-10ms) to decide */

/*
 * PROPOSE -> await APPROVE for a model-originated mutating action. The model's
 * <tool> directive is DATA inside this trusted service — it cannot send IPC
 * frames, cannot compute an accepted MAC, cannot forge a hardware event — so any
 * genuine approval source defeats a rogue model, which is exactly what this gate
 * secures.
 *
 * This routine hands the operator the EXACT ACTION frame bytes they must sign and
 * blocks (bounded) for a cryptographic APPROVAL over the host bridge. Returns 1
 * iff an operator approved THIS frame: HMAC over challenge||frame, bound to the
 * frame's seq+opcode, single-use. No bridge / timeout / denial -> 0, and the
 * caller surfaces an honest refusal observation to the model (never a fabricated
 * success). The incoming APPROVAL frame is read into rx[]/ast — safe here: the
 * original REQUEST's ast was already consumed before run_agentic began, and the
 * main loop refills rx[] fresh on its next iteration.
 *
 * Phase 1b wires the interactive desktop (INIT) as a SECOND operator feeding the
 * same propose->approve->execute seam: the COM2 operator signs the frame (HMAC,
 * approval_check), the desktop approves it by a genuine click relayed over the
 * CAP_IPC-gated channel (approval_interactive_ok). Both verdicts gate the exact
 * same execute path; whichever operator is reachable is proposed to.
 *
 * ponytail: COMPROMISED /AI_SVC.ELF is NOT defended here — it holds CAP_FS_WRITE
 * and could call the mutating syscalls directly, bypassing this userspace gate.
 * Backstops remain (/AI_KEY.BIN write-lock, kernel per-class cap gate, SCRATCH.TAG).
 * Full defense = a kernel-issued per-(pid, action-hash) token consumed by the
 * mutating syscalls; larger kernel change, out of scope for #1.
 */
static int await_operator_approval(const uint8_t *frame, uint32_t flen,
                                   uint32_t seq, uint16_t opcode)
{
    int have_com2 = !g_com2_absent;                    /* host-bridge HMAC operator */
    int have_ipc  = (g_reply_xport == AI_XPORT_IPC);   /* desktop (INIT) operator   */
    if (!have_com2 && !have_ipc) { return 0; }         /* no operator reachable     */

    /* Hand the operator the EXACT ACTION frame. COM2 gets the bytes to sign; INIT
     * gets the same frame over CH_AI_RES and shows it as a Yes/No approval modal. */
    if (have_com2) { (void)sys_ai_send(frame, flen); }
    if (have_ipc)  { (void)ai_ipc_send_frame(CH_AI_RES, frame, flen); }

    for (uint32_t r = 0u; r < APPROVAL_WAIT_ROUNDS; r++) {
        if (have_com2) {
            int64_t got = sys_ai_recv(rx, sizeof(rx));
            if (got == -19) {                           /* -ENODEV: bridge gone */
                g_com2_absent = 1; have_com2 = 0;
                if (!have_ipc) { return 0; }            /* preserve COM2-only deny */
            } else if (got > 0) {
                if (ai_decode(rx, (uint32_t)got, &ast) == AI_REJ_OK &&
                    ast.kind == AI_KIND_APPROVAL && approval_ingest(&ast)) {
                    print("[audit] approval result=received seq=");
                    print_i64((int64_t)g_approval_seq);
                    print(" opcode=");
                    print_i64((int64_t)g_approval_opcode);
                    print("\n");
                }
                /* Whatever arrived, test the gate: it accepts only a MAC over THIS
                 * frame bound to this seq+opcode, and consumes it. */
                if (approval_check(frame, flen, seq, opcode)) { return 1; }
            }
        }
        if (have_ipc) {
            int32_t iframe = ai_ipc_poll_frame(CH_AI_REQ, &g_ipc_reasm);
            if (iframe > 0) {
                for (int32_t k = 0; k < iframe; k++) { rx[k] = g_ipc_reasm.buf[k]; }
                ai_ipc_reasm_init(&g_ipc_reasm);
                if (ai_decode(rx, (uint32_t)iframe, &ast) == AI_REJ_OK &&
                    ast.kind == AI_KIND_APPROVAL &&
                    approval_interactive_ok(&ast, seq, opcode)) {
                    print("[audit] approval result=accepted-interactive seq=");
                    print_i64((int64_t)seq);
                    print(" opcode=");
                    print_i64((int64_t)opcode);
                    print("\n");
                    return 1;
                }
            }
        }
        idle_gap();
    }
    return 0;
}

static void make_banner(char *out)
{
    const char *prefix = "sutra-ai-service ast-v1 challenge=";
    uint32_t n = 0u;
    while (prefix[n]) { out[n] = prefix[n]; n++; }
    char digits[20];
    uint32_t dn = 0u;
    uint64_t v = g_challenge;
    if (v == 0u) { digits[dn++] = '0'; }
    while (v > 0u) { digits[dn++] = (char)('0' + (v % 10u)); v /= 10u; }
    while (dn > 0u) { out[n++] = digits[--dn]; }
    out[n] = '\0';
}

/*
 * OBSERVE. Every event goes into the Phase 6 Context engine on the way past, so
 * draining here never destroys information — it moves it into what system.context
 * reports. Returns how many REAL events were drained.
 *
 * obs_poll() returns 1 (event), 0 (ring empty) or -1 (the kernel could not copy
 * it). A fault is NOT the same as an empty ring, so it is counted separately and
 * reported at exit instead of silently reading as "nothing happened".
 */
static uint32_t drain_obs(int notify_monitor)
{
    obs_event_t ev;
    uint32_t n = 0u;
    for (;;) {
        int got = obs_poll(&ev);
        if (got != 1) {
            if (got < 0) { g_obs_faults++; }
            return n;
        }
        ctx_push_observation(&ev);
        if (notify_monitor && ev.type == OBS_EV_SECURITY_DENIAL) {
            if (g_ignore_cap_probe && ev.data1 == 6u &&
                ev.data2 == CAP_INPUT) {
                g_ignore_cap_probe = 0;
            } else {
                g_monitor_kind = 1u;
                g_monitor_pid = ev.pid;
                g_monitor_data1 = ev.data1;
                g_monitor_data2 = ev.data2;
                g_monitor_pending = 1;
                if (g_monitor_event_count != UINT32_MAX)
                    g_monitor_event_count++;
            }
        } else if (notify_monitor && ev.type == OBS_EV_PROCESS_EXIT &&
                   ev.data1 != 0u) {
            if (g_monitor_kind != 1u) {
                g_monitor_kind = 2u;
                g_monitor_pid = ev.pid;
                g_monitor_data1 = ev.data1;
                g_monitor_data2 = 0u;
            }
            g_monitor_pending = 1;
            if (g_monitor_event_count != UINT32_MAX)
                g_monitor_event_count++;
        }
        n++;
    }
}

static void service_exit(int status, const char *reason)
{
    print("[ai-svc] shutdown reason=");
    print(reason);
    print(" status=");
    print_i64((int64_t)status);
    print("\n");
    sys_exit(status);
    for (;;) { }
}

static uint8_t g_native_hidden[
    QWEN_RUNTIME_MAX_GENERATED_TOKENS * QWEN_RUNTIME_HIDDEN_ELEMENTS * 2u];
static int32_t g_native_full_hidden[
    QWEN_RUNTIME_MAX_GENERATED_TOKENS * QWEN_RUNTIME_HIDDEN_ELEMENTS];
static uint32_t g_native_hidden_offset;

static int native_hidden_chunk(uint32_t offset, const uint8_t *bytes,
                               uint32_t elements, void *context)
{
    (void)context;
    if (!bytes || offset > QWEN_RUNTIME_HIDDEN_ELEMENTS ||
        elements > QWEN_RUNTIME_HIDDEN_ELEMENTS - offset) { return 0; }
    for (uint32_t i = 0u; i < elements; i++) {
        uint32_t at = g_native_hidden_offset + offset + i;
        if (at >= QWEN_RUNTIME_MAX_GENERATED_TOKENS *
                  QWEN_RUNTIME_HIDDEN_ELEMENTS) {
            return 0;
        }
        g_native_hidden[at * 2u] = bytes[i * 2u];
        g_native_hidden[at * 2u + 1u] = bytes[i * 2u + 1u];
    }
    return 1;
}

#if defined(QWEN_GUEST_HIDDEN_DUMP)
static void dump_guest_hidden_q16(const int32_t *hidden)
{
    print("[diagnostic] hidden_q16=");
    for (uint32_t i = 0u; i < QWEN_RUNTIME_HIDDEN_ELEMENTS; i++) {
        if (i != 0u) print(",");
        print_i64((int64_t)hidden[i]);
    }
    print("\n[diagnostic] hidden_q16_end\n");
}
#endif

static uint32_t native_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* Native packets travel inside the normal SUTA transport frame. The kernel
 * framer deliberately knows only SUTA, so accepting a raw SUTN packet here
 * would make a host request disappear during serial resynchronisation. */
static uint32_t native_crc32(const uint8_t *p, uint32_t n)
{
    uint32_t crc = 0xffffffffu;
    for (uint32_t i = 0u; i < n; i++) {
        crc ^= p[i];
        for (uint32_t bit = 0u; bit < 8u; bit++) {
            crc = (crc >> 1) ^ (0xedb88320u & (uint32_t)-(int32_t)(crc & 1u));
        }
    }
    return ~crc;
}

static int native_packet_view(const uint8_t *frame, uint32_t len,
                              const uint8_t **packet, uint32_t *packet_len)
{
    uint32_t body_len;
    uint32_t crc;
    if (!frame || !packet || !packet_len || len < 4u) { return 0; }
    if (frame[0] == AI_NATIVE_MAGIC0 && frame[1] == AI_NATIVE_MAGIC1 &&
        frame[2] == AI_NATIVE_MAGIC2 && frame[3] == AI_NATIVE_MAGIC3) {
        *packet = frame;
        *packet_len = len;
        return 1;
    }
    if (len < AI_HDR_SIZE || frame[0] != 'S' || frame[1] != 'U' ||
        frame[2] != 'T' || frame[3] != 'A' || frame[4] != AI_SCHEMA_VER ||
        frame[5] != 0u || (frame[6] != AI_KIND_REQUEST &&
                           frame[6] != AI_KIND_CANCEL) ||
        frame[7] != 0u) { return 0; }
    body_len = native_le32(frame + 12u);
    if (body_len > AI_BODY_MAX || body_len + AI_HDR_SIZE != len) { return 0; }
    crc = native_le32(frame + 16u);
    if (native_crc32(frame + AI_HDR_SIZE, body_len) != crc ||
        body_len < 4u || frame[AI_HDR_SIZE] != AI_NATIVE_MAGIC0 ||
        frame[AI_HDR_SIZE + 1u] != AI_NATIVE_MAGIC1 ||
        frame[AI_HDR_SIZE + 2u] != AI_NATIVE_MAGIC2 ||
        frame[AI_HDR_SIZE + 3u] != AI_NATIVE_MAGIC3) { return 0; }
    *packet = frame + AI_HDR_SIZE;
    *packet_len = body_len;
    return 1;
}

static void native_detail(ai_native_response_t *r, const char *text)
{
    uint32_t i = 0u;
    while (text[i] && i < AI_STR_MAX) { r->detail[i] = text[i]; i++; }
    r->detail[i] = '\0';
}

static int native_send_response(uint32_t id, uint8_t kind, uint8_t status,
                                uint32_t emitted, const char *detail)
{
    ai_native_response_t r;
    uint32_t n;
    r.request_id = id;
    r.kind = kind;
    r.status = status;
    r.token_id = 0u;
    r.emitted = emitted;
    native_detail(&r, detail);
    n = ai_native_encode_response(&r, tx, sizeof(tx));
    if (n == 0u || sys_ai_send(tx, n) != (int64_t)n) {
        g_native_transport_failed = 1;
        return 0;
    }
    return 1;
}

static int native_deadline_expired(uint64_t start, uint32_t timeout_ms)
{
    uint64_t now = sys_uptime_ms();
    return now >= start && now - start > (uint64_t)timeout_ms;
}

static uint8_t native_status_for_result(int result)
{
    switch (result) {
    case QWEN_STREAM_BAD_ARGUMENT: return AI_NATIVE_STATUS_INVALID;
    case QWEN_STREAM_LIMIT:        return AI_NATIVE_STATUS_BACKEND_UNAVAILABLE;
    case QWEN_STREAM_OOM:          return AI_NATIVE_STATUS_OOM;
    case QWEN_STREAM_TIMEOUT:      return AI_NATIVE_STATUS_TIMEOUT;
    case QWEN_STREAM_RESTART_REQUIRED:
                                      return AI_NATIVE_STATUS_RESTART_REQUIRED;
    case QWEN_STREAM_NOT_FOUND:
    case QWEN_STREAM_MALFORMED:
    case QWEN_STREAM_UNSUPPORTED:  return AI_NATIVE_STATUS_BACKEND_UNAVAILABLE;
    case QWEN_STREAM_IO:
    case QWEN_STREAM_OFFSET:
    default:                       return AI_NATIVE_STATUS_ERROR;
    }
}

static void native_runtime_reset(void)
{
    qwen_runtime_session_reset();
    qwen_runtime_stream_reset();
}

static const char *native_status_detail(uint8_t status, const char *stage)
{
    if (status == AI_NATIVE_STATUS_OOM) {
        return "production runtime memory/shape limit at stage";
    }
    if (status == AI_NATIVE_STATUS_RESTART_REQUIRED) {
        return "production runtime requires restart after failed request";
    }
    if (status == AI_NATIVE_STATUS_TIMEOUT) {
        return "production runtime deadline exceeded at stage";
    }
    if (status == AI_NATIVE_STATUS_BACKEND_UNAVAILABLE) {
        return "production model tensor unavailable at stage";
    }
    if (status == AI_NATIVE_STATUS_INVALID) {
        return "invalid production inference request";
    }
    (void)stage;
    return "production runtime I/O failure at stage";
}

static int native_runtime_error(uint32_t request_id, uint32_t emitted,
                                const char *stage, int result)
{
    uint8_t status = native_status_for_result(result);
    const char *detail = native_status_detail(status, stage);
    if (result == QWEN_STREAM_LIMIT) {
        detail = "production runtime bounded limit at stage";
    }
    print("[ai-svc] NATIVE ERROR stage=");
    print(stage);
    print(" code=");
    print_i64((int64_t)result);
    print(" status=");
    print(ai_native_status_name(status));
    print("\n");
    return native_send_response(request_id, AI_NATIVE_ERROR, status, emitted,
                                detail);
}

/*
 * A native request is synchronous, but the bridge remains non-blocking. Poll
 * between every bounded runtime stage and from the token callback so a queued
 * CANCEL is never converted into a successful token. A second request received
 * while busy is consumed and rejected rather than being mistaken for a cancel.
 */
static int native_control_checkpoint(uint64_t start, uint32_t timeout_ms)
{
    int64_t got = sys_ai_recv(g_native_control, sizeof(g_native_control));
    if (got == -19) {
        g_com2_absent = 1;
    } else if (got < 0) {
        g_native_transport_failed = 1;
        return -1;
    } else if (got > 0) {
        const uint8_t *packet;
        uint32_t packet_len;
        if (native_packet_view(g_native_control, (uint32_t)got,
                               &packet, &packet_len)) {
            ai_native_request_t request;
            uint32_t cancel_id = 0u;
            uint32_t kind = ai_native_decode(packet, packet_len,
                                             &request, &cancel_id);
            if (kind == AI_NATIVE_CANCEL && cancel_id == g_native_active_request) {
                g_native_cancelled = 1;
                return 1;
            }
            if (kind == AI_NATIVE_REQUEST) {
                (void)native_send_response(request.request_id, AI_NATIVE_ERROR,
                                           AI_NATIVE_STATUS_ERROR, 0u,
                                           "request rejected while inference is busy");
            }
        }
    }
    if (native_deadline_expired(start, timeout_ms)) { return 2; }
    return g_native_cancelled ? 1 : 0;
}

struct native_generation_context {
    uint32_t request_id;
    uint32_t emitted;
    uint64_t start;
    uint32_t timeout_ms;
    int send_failed;
    int timed_out;
    int cancelled;
};

static int native_token_callback(uint32_t token_id, void *opaque)
{
    struct native_generation_context *context =
        (struct native_generation_context *)opaque;
    if (!context) { return 0; }
    int checkpoint = native_control_checkpoint(context->start, context->timeout_ms);
    if (checkpoint == 1) {
        context->cancelled = 1;
        return 0;
    }
    if (checkpoint == 2) {
        context->timed_out = 1;
        return 0;
    }
    if (checkpoint < 0) {
        context->send_failed = 1;
        return 0;
    }
    ai_native_response_t response;
    response.request_id = context->request_id;
    response.kind = AI_NATIVE_TOKEN;
    response.status = AI_NATIVE_STATUS_OK;
    response.token_id = token_id;
    response.emitted = context->emitted + 1u;
    native_detail(&response, "generated token");
    uint32_t length = ai_native_encode_response(&response, tx, sizeof(tx));
    if (length == 0u || sys_ai_send(tx, length) != (int64_t)length) {
        context->send_failed = 1;
        return 0;
    }
    context->emitted++;
    print("[ai-svc] NATIVE TOKEN id=");
    print_i64((int64_t)token_id);
    print(" emitted=");
    print_i64((int64_t)context->emitted);
    print("\n");
    return 1;
}

struct native_full_logit_context {
    uint32_t request_id;
    uint32_t seen;
    uint32_t candidate_ids[256];
    int32_t candidate_logits[256];
    uint64_t start;
    uint32_t timeout_ms;
    uint32_t random_state;
    int cancelled;
    int timed_out;
    int failed;
};

static int native_full_logit_callback(uint32_t token_id, int32_t logit_q16,
                                      void *opaque)
{
    struct native_full_logit_context *context =
        (struct native_full_logit_context *)opaque;
    if (!context) { return 0; }
    if ((token_id & 63u) == 0u) {
        int checkpoint = native_control_checkpoint(context->start,
                                                   context->timeout_ms);
        if (checkpoint == 1) {
            context->cancelled = 1;
            return 0;
        }
        if (checkpoint == 2) {
            context->timed_out = 1;
            return 0;
        }
        if (checkpoint < 0) {
            context->failed = 1;
            return 0;
        }
    }
    uint32_t count = context->seen < 256u ? context->seen : 256u;
    uint32_t at = count;
    while (at != 0u &&
           context->candidate_logits[at - 1u] < logit_q16) {
        at--;
    }
    if (count < 256u) {
        for (uint32_t i = count; i > at; i--) {
            context->candidate_ids[i] = context->candidate_ids[i - 1u];
            context->candidate_logits[i] =
                context->candidate_logits[i - 1u];
        }
        context->candidate_ids[at] = token_id;
        context->candidate_logits[at] = logit_q16;
    } else if (at < 256u) {
        for (uint32_t i = 255u; i > at; i--) {
            context->candidate_ids[i] = context->candidate_ids[i - 1u];
            context->candidate_logits[i] =
                context->candidate_logits[i - 1u];
        }
        context->candidate_ids[at] = token_id;
        context->candidate_logits[at] = logit_q16;
    }
    context->seen++;
    return 1;
}

struct native_runtime_control_context {
    uint64_t start;
    uint32_t timeout_ms;
};

static int native_runtime_checkpoint(void *opaque)
{
    struct native_runtime_control_context *control =
        (struct native_runtime_control_context *)opaque;
    if (!control) return QWEN_STREAM_BAD_ARGUMENT;
    int checkpoint = native_control_checkpoint(control->start,
                                               control->timeout_ms);
    return checkpoint == 1 ? QWEN_STREAM_IO :
           checkpoint == 2 ? QWEN_STREAM_TIMEOUT :
           checkpoint < 0 ? QWEN_STREAM_IO : QWEN_STREAM_OK;
}

static int native_full_layers(const uint8_t *hidden, uint32_t token_count,
                              int32_t *out, uint64_t start,
                              uint32_t timeout_ms)
{
    struct native_runtime_control_context control = { start, timeout_ms };
    int checkpoint = native_control_checkpoint(start, timeout_ms);
    if (checkpoint != 0) {
        return checkpoint == 1 ? QWEN_STREAM_IO :
               checkpoint == 2 ? QWEN_STREAM_TIMEOUT : QWEN_STREAM_IO;
    }
    int result = qwen_runtime_stream_all_layers_controlled(
        hidden, token_count, out, native_runtime_checkpoint, &control);
    if (result != QWEN_STREAM_OK) { return result; }
    checkpoint = native_control_checkpoint(start, timeout_ms);
    if (checkpoint == 1) { return QWEN_STREAM_IO; }
    if (checkpoint == 2) { return QWEN_STREAM_TIMEOUT; }
    if (checkpoint < 0) { return QWEN_STREAM_IO; }
    return QWEN_STREAM_OK;
}

/* Incremental single-token decode: pushes one new token embedding through all
 * 28 layers reading the cache prefill/prior decodes populated (O(1) in
 * sequence length instead of native_full_layers' O(n) recompute). */
static int native_decode_layers(const uint8_t *token_hidden, int32_t *out,
                                uint64_t start, uint32_t timeout_ms)
{
    struct native_runtime_control_context control = { start, timeout_ms };
    int checkpoint = native_control_checkpoint(start, timeout_ms);
    if (checkpoint != 0) {
        return checkpoint == 1 ? QWEN_STREAM_IO :
               checkpoint == 2 ? QWEN_STREAM_TIMEOUT : QWEN_STREAM_IO;
    }
    int result = qwen_runtime_decode_step_controlled(
        token_hidden, out, native_runtime_checkpoint, &control);
    if (result != QWEN_STREAM_OK) { return result; }
    checkpoint = native_control_checkpoint(start, timeout_ms);
    if (checkpoint == 1) { return QWEN_STREAM_IO; }
    if (checkpoint == 2) { return QWEN_STREAM_TIMEOUT; }
    if (checkpoint < 0) { return QWEN_STREAM_IO; }
    return QWEN_STREAM_OK;
}

static int handle_native_frame(const uint8_t *packet, uint32_t len)
{
    ai_native_request_t request;
    uint32_t cancel_id = 0u;
    uint32_t kind = ai_native_decode(packet, len, &request, &cancel_id);
    if (kind == AI_NATIVE_CANCEL) {
        if (!native_send_response(cancel_id, AI_NATIVE_ERROR,
                                  AI_NATIVE_STATUS_CANCELLED, 0u, "cancelled")) {
            print("[ai-svc] native cancellation response send failed\n");
            return 0;
        }
        return 1;
    }
    if (kind != AI_NATIVE_REQUEST) {
        (void)native_send_response(1u, AI_NATIVE_ERROR,
                                   AI_NATIVE_STATUS_INVALID, 0u, "invalid");
        return g_native_transport_failed ? 0 : 1;
    }
    print("[ai-svc] NATIVE INFERENCE START request=");
    print_i64((int64_t)request.request_id);
    print("\n");

    g_native_active_request = request.request_id;
    g_native_cancelled = 0;
    g_native_transport_failed = 0;
    if (request.input_kind != AI_NATIVE_INPUT_TOKENS ||
        request.token_count != 1u || request.timeout_ms == 0u ||
        request.timeout_ms > NATIVE_TIMEOUT_MAX_MS ||
        request.max_new_tokens == 0u ||
        request.max_new_tokens > QWEN_RUNTIME_MAX_GENERATED_TOKENS ||
        request.token_ids[0] >= QWEN_RUNTIME_MAX_VOCAB_ROWS) {
        (void)native_send_response(request.request_id, AI_NATIVE_ERROR,
                                   AI_NATIVE_STATUS_INVALID, 0u,
                                   "one token input, vocabulary token ID, and a positive generated token count required");
        g_native_active_request = 0u;
        return g_native_transport_failed ? 0 : 1;
    }
    if (!g_model_ready) {
        (void)native_send_response(request.request_id, AI_NATIVE_ERROR,
                                   AI_NATIVE_STATUS_BACKEND_UNAVAILABLE, 0u,
                                   "production model package unavailable");
        g_native_active_request = 0u;
        return g_native_transport_failed ? 0 : 1;
    }
    int limit_result = qwen_runtime_check_limits(
        request.token_count, request.max_new_tokens,
        QWEN_RUNTIME_STATIC_WORKSPACE_BYTES, request.timeout_ms);
    if (limit_result != QWEN_STREAM_OK) {
        (void)native_runtime_error(request.request_id, 0u, "request limits",
                                   limit_result);
        native_runtime_reset();
        g_native_active_request = 0u;
        return g_native_transport_failed ? 0 : 1;
    }

    uint64_t start = sys_uptime_ms();
    uint64_t prefill_start = start;
    native_runtime_reset();
    g_native_hidden_offset = 0u;
    uint64_t offset = (uint64_t)request.token_ids[0] *
                      (uint64_t)QWEN_RUNTIME_HIDDEN_ELEMENTS;
    int checkpoint = native_control_checkpoint(start, request.timeout_ms);
    if (checkpoint != 0) {
        uint8_t status = checkpoint == 1 ? AI_NATIVE_STATUS_CANCELLED :
                         checkpoint == 2 ? AI_NATIVE_STATUS_TIMEOUT :
                         AI_NATIVE_STATUS_ERROR;
        (void)native_send_response(request.request_id, AI_NATIVE_ERROR,
                                   status, 0u, status == AI_NATIVE_STATUS_CANCELLED ?
                                   "cancelled" : status == AI_NATIVE_STATUS_TIMEOUT ?
                                   "timeout before embedding" : "bridge unavailable");
        native_runtime_reset();
        g_native_active_request = 0u;
        return checkpoint < 0 ? 0 : 1;
    }
    int result = qwen_runtime_stream_bf16("model.embed_tokens.weight", offset,
                                          QWEN_RUNTIME_HIDDEN_ELEMENTS,
                                          native_hidden_chunk, 0);
    if (result != QWEN_STREAM_OK) {
        (void)native_runtime_error(request.request_id, 0u, "embedding", result);
        native_runtime_reset();
        g_native_active_request = 0u;
        return g_native_transport_failed ? 0 : 1;
    }
    checkpoint = native_control_checkpoint(start, request.timeout_ms);
    if (checkpoint != 0) {
        uint8_t status = checkpoint == 1 ? AI_NATIVE_STATUS_CANCELLED :
                         checkpoint == 2 ? AI_NATIVE_STATUS_TIMEOUT :
                         AI_NATIVE_STATUS_ERROR;
        (void)native_send_response(request.request_id, AI_NATIVE_ERROR, status, 0u,
                                   status == AI_NATIVE_STATUS_CANCELLED ?
                                   "cancelled" : status == AI_NATIVE_STATUS_TIMEOUT ?
                                   "timeout" : "bridge unavailable");
        native_runtime_reset();
        g_native_active_request = 0u;
        return checkpoint < 0 ? 0 : 1;
    }

    result = native_full_layers(g_native_hidden, request.token_count,
                                g_native_full_hidden, start,
                                request.timeout_ms);
    if (result != QWEN_STREAM_OK) {
        uint8_t status = g_native_cancelled ? AI_NATIVE_STATUS_CANCELLED :
                         result == QWEN_STREAM_TIMEOUT ||
                         native_deadline_expired(start, request.timeout_ms) ?
                         AI_NATIVE_STATUS_TIMEOUT :
                         native_status_for_result(result);
        (void)native_send_response(request.request_id, AI_NATIVE_ERROR,
                                   status, 0u,
                                   status == AI_NATIVE_STATUS_CANCELLED ?
                                   "cancelled during full-layer inference" :
                                   status == AI_NATIVE_STATUS_TIMEOUT ?
                                   "full-layer inference timeout" :
                                   "full-layer production runtime failure");
        native_runtime_reset();
        g_native_active_request = 0u;
        return g_native_transport_failed ? 0 : 1;
    }
    print("[ai-svc] native_prefill_ms=");
    print_i64((int64_t)(sys_uptime_ms() - prefill_start));
    print("\n");
#if defined(QWEN_GUEST_HIDDEN_DUMP)
    if (request.token_count == 1u && request.token_ids[0] == 151644u)
        dump_guest_hidden_q16(g_native_full_hidden);
#endif
    ai_native_response_t stage;
    stage.request_id = request.request_id;
    stage.kind = AI_NATIVE_DONE;
    stage.status = AI_NATIVE_STATUS_STAGE_FULL_LAYERS;
    stage.token_id = 0u;
    stage.emitted = 0u;
    native_detail(&stage, "full transformer layers complete");
    uint32_t stage_len = ai_native_encode_response(&stage, tx, sizeof(tx));
    if (stage_len == 0u || sys_ai_send(tx, stage_len) != (int64_t)stage_len) {
        g_native_transport_failed = 1;
        native_runtime_reset();
        g_native_active_request = 0u;
        return 0;
    }
    struct native_generation_context generation = {
        request.request_id, 0u, start, request.timeout_ms, 0, 0, 0
    };
    uint32_t token_count = request.token_count;
    uint32_t sample_state = request.request_id ^ 0x5355544eu;
    int generated = QWEN_STREAM_OK;
    while (generation.emitted < request.max_new_tokens) {
        uint64_t logits_start = sys_uptime_ms();
        struct native_full_logit_context logits = {
            request.request_id, 0u, {0}, {0}, start, request.timeout_ms,
            sample_state, 0, 0, 0
        };
        generated = qwen_runtime_stream_full_logits(
            &g_native_full_hidden[(token_count - 1u) *
                                  QWEN_RUNTIME_HIDDEN_ELEMENTS],
            QWEN_RUNTIME_MAX_VOCAB_ROWS, native_full_logit_callback, &logits);
        if (logits.cancelled || g_native_cancelled) {
            generation.cancelled = 1;
            break;
        }
        if (logits.timed_out || native_deadline_expired(start,
                                                         request.timeout_ms)) {
            generation.timed_out = 1;
            break;
        }
        if (logits.failed || generated != QWEN_STREAM_OK) {
            break;
        }
        if (logits.seen == 0u) {
            generated = QWEN_STREAM_IO;
            break;
        }
        print("[ai-svc] NATIVE LOGITS rows=");
        print_i64((int64_t)QWEN_RUNTIME_MAX_VOCAB_ROWS);
        print(" candidates=");
        print_i64((int64_t)(logits.seen < 256u ? logits.seen : 256u));
        print("\n");
        print("[ai-svc] NATIVE FULL LOGITS rows=");
        print_i64((int64_t)logits.seen);
        print("\n");
#if defined(QWEN_GUEST_HIDDEN_DUMP)
        {
            /* Same gate as dump_guest_hidden_q16: the host numerical gate
             * (QWEN3_GUEST_OBSERVATION) needs the guest's top candidates for
             * the golden input token to compare against the host oracle's
             * argmax. The context keeps at most 256 sorted candidates. */
            if (request.token_ids[0] == 151644u) {
                uint32_t dump_count = logits.seen < 16u ? logits.seen : 16u;
                print("[diagnostic] top_logits=");
                for (uint32_t i = 0u; i < dump_count; i++) {
                    if (i != 0u) print(",");
                    print("[");
                    print_i64((int64_t)logits.candidate_ids[i]);
                    print(",");
                    print_i64((int64_t)logits.candidate_logits[i]);
                    print("]");
                }
                print("\n[diagnostic] top_logits_end\n");
            }
        }
#endif
        print("[ai-svc] native_logits_ms=");
        print_i64((int64_t)(sys_uptime_ms() - logits_start));
        print("\n");
        uint32_t selected = 0u;
        uint32_t candidate_count = logits.seen < 256u ? logits.seen : 256u;
        generated = qwen_runtime_sample_logits(
            logits.candidate_logits, candidate_count,
            candidate_count < GEN_TOP_K ? candidate_count : GEN_TOP_K,
            GEN_TEMP_Q16,
            &sample_state, &selected);
        if (generated != QWEN_STREAM_OK) { break; }
        selected = logits.candidate_ids[selected];
        if (selected == QWEN_RUNTIME_EOS_TOKEN) {
            generated = QWEN_STREAM_EOS;
            break;
        }
        if (!native_token_callback(selected, &generation)) { break; }
        if (generation.emitted >= request.max_new_tokens) { break; }
        g_native_hidden_offset = token_count * QWEN_RUNTIME_HIDDEN_ELEMENTS;
        result = qwen_runtime_stream_bf16(
            "model.embed_tokens.weight",
            (uint64_t)selected * QWEN_RUNTIME_HIDDEN_ELEMENTS,
            QWEN_RUNTIME_HIDDEN_ELEMENTS, native_hidden_chunk, 0);
        if (result != QWEN_STREAM_OK) {
            generated = result;
            break;
        }
        token_count++;
        uint64_t decode_start = sys_uptime_ms();
        generated = native_decode_layers(
            &g_native_hidden[(token_count - 1u) *
                             QWEN_RUNTIME_HIDDEN_ELEMENTS * 2u],
            &g_native_full_hidden[(token_count - 1u) *
                                  QWEN_RUNTIME_HIDDEN_ELEMENTS],
            start, request.timeout_ms);
        if (generated != QWEN_STREAM_OK) { break; }
        print("[ai-svc] native_decode_ms=");
        print_i64((int64_t)(sys_uptime_ms() - decode_start));
        print("\n");
    }
    if (generation.cancelled || g_native_cancelled) {
        native_runtime_reset();
        (void)native_send_response(request.request_id, AI_NATIVE_ERROR,
                                   AI_NATIVE_STATUS_CANCELLED, generation.emitted,
                                   "cancelled during production inference");
        print("[ai-svc] NATIVE INFERENCE CANCELLED request=");
        print_i64((int64_t)request.request_id);
        print("\n");
        g_native_active_request = 0u;
        return g_native_transport_failed ? 0 : 1;
    }
    if (generation.timed_out || native_deadline_expired(start, request.timeout_ms)) {
        native_runtime_reset();
        (void)native_send_response(request.request_id, AI_NATIVE_ERROR,
                                   AI_NATIVE_STATUS_TIMEOUT, generation.emitted,
                                   "native generation timeout");
        print("[ai-svc] NATIVE INFERENCE TIMEOUT request=");
        print_i64((int64_t)request.request_id);
        print("\n");
        g_native_active_request = 0u;
        return g_native_transport_failed ? 0 : 1;
    }
    if (generation.send_failed) {
        print("[ai-svc] native token callback send failed\n");
        native_runtime_reset();
        return 0;
    }
    if (generated != QWEN_STREAM_OK && generated != QWEN_STREAM_EOS) {
        (void)native_runtime_error(request.request_id, generation.emitted,
                                   "generation", generated);
        native_runtime_reset();
        g_native_active_request = 0u;
        return g_native_transport_failed ? 0 : 1;
    }
    print("[ai-svc] NATIVE INFERENCE PASS generated_tokens=");
    print_i64((int64_t)generation.emitted);
    print("\n");
    /*
     * COM2 is a polled 16550 path.  SYS_AI_SEND returns once bytes are in the
     * UART FIFO, not once a TCP serial backend has drained them.  Give a
     * streamed TOKEN response enough time to leave the FIFO before sending
     * the terminal DONE response, preserving the response stream ordering.
     */
    idle_gap();
    idle_gap();
    if (!native_send_response(request.request_id, AI_NATIVE_DONE,
                              AI_NATIVE_STATUS_OK, generation.emitted,
                              generated == QWEN_STREAM_EOS ?
                              "native generation reached EOS" :
                              "native generation complete")) {
        native_runtime_reset();
        g_native_active_request = 0u;
        return 0;
    }
    native_runtime_reset();
    g_native_active_request = 0u;
    return 1;
}

/* ---- desktop text REQUEST -> real inference -> text reply -----------------
 * Turns a free-text prompt into token IDs (on-guest tokenizer), runs the real
 * transformer to generate a continuation, and decodes it back to text. This is
 * the "talk" path the desktop uses over IPC; it reuses the same native runtime
 * primitives the COM2 native path uses, so there is one inference engine. */
#define TOK_BLOB_MAX     (8u * 1024u * 1024u)   /* SUTOK1 table (~5.9MB)      */
#define CHAT_MAX         8192u   /* holds the whole growing agentic transcript */
#define PROMPT_IDS_MAX   4096u   /* transcript re-tokenized in full each step  */
#define GEN_MAX_TOKENS   384u    /* room for a bounded source-file tool call */
#ifndef CHAT_MAX_TOKENS
#define CHAT_MAX_TOKENS   64u    /* bound ordinary chat/terminal response latency */
#endif
#define MONITOR_MAX_TOKENS 48u   /* concise proactive notices, bounded separately */
#define REPLY_TEXT_MAX   (AI_STR_MAX + 1u)
#define TURN_MAX         2048u   /* one assistant turn's decoded bytes         */
#define AGENT_MAX_STEPS  8u      /* folder + several files, then a final answer */
static struct qwen_runtime_tokenizer g_tokenizer;
static int g_tokenizer_ready;
static uint8_t g_tok_blob[TOK_BLOB_MAX];
static char g_chat[CHAT_MAX];
static uint32_t g_prompt_ids[PROMPT_IDS_MAX];
static uint8_t g_reply_bytes[REPLY_TEXT_MAX];
static char g_turn[TURN_MAX];              /* current assistant turn text       */
static uint8_t g_tool_frame[AI_FRAME_MAX]; /* scratch: encode/decode a tool call */
static ai_ast_t g_tool_ast;                /* decoded tool call (not tx/rx ast)  */

/* send_frame is defined further down; the streaming reply path needs it. `args`
 * is the file-scope frame arg array (declared at top). */
static int send_frame(uint16_t kind, uint32_t seq, uint16_t opcode, uint16_t n);

/*
 * Reply streaming protocol (RESULT frames, one AST frame each):
 *   args[0] = AI_E_* status   args[1] = 1 => more chunks follow, 0 => final
 * args[2] = non-empty text chunk when present; the final empty chunk omits it
 * A short reply is one final frame; a long reply is many "more" frames then one
 * final frame. Receivers append any args[2] text and finish when args[1]==0.
 * This removes the single-frame 255-byte cap and allows incremental rendering.
 */
static int emit_reply_chunk(uint32_t seq, uint16_t opcode, int err, int more,
                            const char *text)
{
    arg_u64(&args[0], (uint64_t)err);
    arg_u64(&args[1], more ? 1u : 0u);
    if (!text || !text[0])
        return send_frame(AI_KIND_RESULT, seq, opcode, 2);
    ai_arg_set_str(&args[2], AI_T_STR, text);
    return send_frame(AI_KIND_RESULT, seq, opcode, 3);
}

static void notify_desktop(const char *text)
{
    int previous_xport = g_reply_xport;
    g_reply_xport = AI_XPORT_IPC;
    (void)emit_reply_chunk(0u, 0u, AI_E_OK, 0, text);
    g_reply_xport = previous_xport;
}

static int load_tokenizer_tables(void)
{
    int64_t fd;
    __asm__ volatile("int $0x80" : "=a"(fd)
                     : "a"(SC_FILE_OPEN), "D"("/TOKENIZR.BIN"), "S"(1u)  /* RDONLY */
                     : "memory");
    if (fd < 0) return 0;
    uint32_t total = 0u;
    for (;;) {
        int64_t got;
        uint32_t want = TOK_BLOB_MAX - total;
        __asm__ volatile("int $0x80" : "=a"(got)
                         : "a"(SC_FILE_READ), "D"((uint64_t)fd),
                           "S"(g_tok_blob + total), "d"(want)
                         : "memory");
        if (got <= 0) break;
        total += (uint32_t)got;
        if (total >= TOK_BLOB_MAX) break;
    }
    __asm__ volatile("int $0x80" : : "a"(SC_FILE_CLOSE), "D"((uint64_t)fd) : "memory");
    if (total == 0u) return 0;
    return qwen_runtime_load_tokenizer(g_tok_blob, total, &g_tokenizer)
           == QWEN_STREAM_OK;
}

static int chat_append(uint32_t *at, const char *s)
{
    while (*s) {
        if (*at >= CHAT_MAX) return 0;
        g_chat[(*at)++] = *s++;
    }
    return 1;
}

/* Append n bytes verbatim (model output may contain any byte). Truncates at cap. */
static int chat_append_n(uint32_t *at, const char *s, uint32_t n)
{
    for (uint32_t i = 0u; i < n; i++) {
        if (*at >= CHAT_MAX) return 0;
        g_chat[(*at)++] = s[i];
    }
    return 1;
}

static int chat_append_tool_summary(uint32_t *at, const char *summary)
{
    if (!summary) return 1;
    for (uint32_t i = 0u; summary[i]; i++) {
        char c = summary[i];
        if (!chat_append_n(at, &c, 1u)) return 0;
        if (c == '.' && (summary[i + 1u] == ' ' || summary[i + 1u] == '\0'))
            return 1;
    }
    return 1;
}

/* ---- tiny freestanding string helpers for tool-directive parsing ---------- */
static uint32_t str_len(const char *s) { uint32_t n = 0u; while (s[n]) n++; return n; }

/* Index of the first occurrence of NUL-terminated `needle` in hay[0..hlen), or -1. */
static int str_find(const char *hay, uint32_t hlen, const char *needle)
{
    uint32_t nl = str_len(needle);
    if (nl == 0u || nl > hlen) return -1;
    for (uint32_t i = 0u; i + nl <= hlen; i++) {
        uint32_t j = 0u;
        while (j < nl && hay[i + j] == needle[j]) j++;
        if (j == nl) return (int)i;
    }
    return -1;
}

/* Registry lookup by published name (the pure module only indexes by opcode). */
static const ai_tool_t *tool_by_name(const char *name, uint32_t nlen)
{
    uint32_t n = 0u;
    const ai_tool_t *tools = ai_tools(&n);
    for (uint32_t i = 0u; i < n; i++) {
        uint32_t tl = str_len(tools[i].name);
        if (tl != nlen) continue;
        uint32_t j = 0u;
        while (j < nlen && tools[i].name[j] == name[j]) j++;
        if (j == nlen) return &tools[i];
    }
    return 0;
}

/* Safe to auto-run in the autonomous loop iff implemented AND purely observational.
 * Mutations carry requires_confirmation and need an operator HMAC the model cannot
 * forge — those are NEVER auto-dispatched from model output. */
static int tool_auto_runnable(const ai_tool_t *t)
{
    return t && t->implemented && t->risk_class == AI_RISK_READ_ONLY &&
           !t->requires_confirmation;
}

/* Parse an unsigned decimal from field[0..len). Returns 0 on any non-digit. */
static int parse_u64_field(const char *f, uint32_t len, uint64_t *out)
{
    if (len == 0u) return 0;
    uint64_t v = 0u;
    for (uint32_t i = 0u; i < len; i++) {
        if (f[i] < '0' || f[i] > '9') return 0;
        v = v * 10u + (uint64_t)(f[i] - '0');
    }
    *out = v;
    return 1;
}

/* Copy field[0..len) into a NUL-terminated scratch (bounded AI_STR_MAX). */
static void field_cstr(const char *f, uint32_t len, char *out)
{
    if (len > AI_STR_MAX) len = AI_STR_MAX;
    for (uint32_t i = 0u; i < len; i++) out[i] = f[i];
    out[len] = 0;
}

/* Stream text[0..len) to the requester as RESULT "more" chunks (<=255B each).
 * Does NOT send the closing final frame — the caller sends exactly one. */
static int emit_text_chunked(uint32_t seq, uint16_t opcode,
                             const char *text, uint32_t len)
{
    uint32_t off = 0u;
    uint32_t chunk_len = 0u;
    static const char hex[] = "0123456789ABCDEF";
    /* AST strings are printable ASCII; expose any other model bytes as \xNN. */
    while (off < len) {
        uint8_t byte = (uint8_t)text[off++];
        int printable = byte >= 0x20u && byte <= 0x7Eu;
        int whitespace = byte == '\t' || byte == '\n';
        uint32_t encoded_len = (printable || whitespace) ? 1u : 4u;
        if (chunk_len + encoded_len > AI_STR_MAX) {
            g_reply_bytes[chunk_len] = 0;
            if (!emit_reply_chunk(seq, opcode, AI_E_OK, 1,
                                  (const char *)g_reply_bytes)) return 0;
            chunk_len = 0u;
        }
        if (encoded_len == 1u) {
            g_reply_bytes[chunk_len++] = byte;
        } else {
            g_reply_bytes[chunk_len++] = '\\';
            g_reply_bytes[chunk_len++] = 'x';
            g_reply_bytes[chunk_len++] = (uint8_t)hex[byte >> 4];
            g_reply_bytes[chunk_len++] = (uint8_t)hex[byte & 0x0Fu];
        }
    }
    if (chunk_len != 0u) {
        g_reply_bytes[chunk_len] = 0;
        if (!emit_reply_chunk(seq, opcode, AI_E_OK, 1,
                              (const char *)g_reply_bytes)) return 0;
    }
    return 1;
}

/*
 * Run ONE assistant turn over the transcript already assembled in g_chat[0..at).
 * Resets the KV cache (so a fresh full re-prefill is correct — every agentic step
 * re-prefills the whole growing conversation), runs the real transformer, and
 * greedily/top-k samples a continuation. Decoded bytes are ACCUMULATED into
 * g_turn (NUL-terminated, bounded TURN_MAX) rather than streamed, so the caller
 * can inspect the turn for a tool directive before deciding what the user sees.
 * Generation stops at EOS, at GEN_MAX_TOKENS, or as soon as g_turn contains the
 * "</tool>" close tag (a complete tool call — no point generating further).
 * *turn_len receives the byte length. Returns AI_E_OK, or an AI_E_* error.
 */
static int generate_turn(uint32_t at, uint32_t *turn_len, uint32_t max_tokens)
{
    *turn_len = 0u;
    g_turn[0] = 0;
    if (max_tokens == 0u || max_tokens > GEN_MAX_TOKENS)
        max_tokens = GEN_MAX_TOKENS;
    native_runtime_reset();   /* KV must be empty before a full prefill */

    uint32_t n_prompt = 0u;
    int rc = qwen_runtime_encode_text((const uint8_t *)g_chat, at, &g_tokenizer,
                                      g_prompt_ids, PROMPT_IDS_MAX, &n_prompt);
    if (rc != QWEN_STREAM_OK || n_prompt == 0u) {
        print("[ai-svc] text inference tokenize failed rc=");
        print_i64(rc);
        print(" tokens=");
        print_i64((int64_t)n_prompt);
        print("\n");
        return AI_E_UNSUPPORTED;
    }
    if (n_prompt > QWEN_RUNTIME_KV_CACHE_TOKENS ||
        max_tokens > QWEN_RUNTIME_KV_CACHE_TOKENS - n_prompt) {
        print("[ai-svc] text inference prompt exceeds KV cache: prompt_tokens=");
        print_i64((int64_t)n_prompt);
        print(" generation_limit=");
        print_i64((int64_t)max_tokens);
        print(" cache_tokens=");
        print_i64((int64_t)QWEN_RUNTIME_KV_CACHE_TOKENS);
        print("\n");
        return AI_E_INVAL;
    }
    print("[ai-svc] text inference prompt tokens=");
    print_i64((int64_t)n_prompt);
    print(" max_new_tokens=");
    print_i64((int64_t)max_tokens);
    print("\n");

    uint64_t start = sys_uptime_ms();
    uint64_t prefill_start = start;
    uint32_t timeout_ms = NATIVE_TIMEOUT_MAX_MS;
    for (uint32_t p = 0u; p < n_prompt; p++) {
        g_native_hidden_offset = p * QWEN_RUNTIME_HIDDEN_ELEMENTS;
        rc = qwen_runtime_stream_bf16("model.embed_tokens.weight",
            (uint64_t)g_prompt_ids[p] * QWEN_RUNTIME_HIDDEN_ELEMENTS,
            QWEN_RUNTIME_HIDDEN_ELEMENTS, native_hidden_chunk, 0);
        if (rc != QWEN_STREAM_OK) {
            print("[ai-svc] text inference prompt embedding failed token=");
            print_i64((int64_t)p);
            print(" rc=");
            print_i64(rc);
            print("\n");
            return AI_E_IO;
        }
    }
    uint32_t token_count = n_prompt;
    rc = native_full_layers(g_native_hidden, token_count, g_native_full_hidden,
                            start, timeout_ms);
    if (rc != QWEN_STREAM_OK) {
        print("[ai-svc] text inference prompt layers failed tokens=");
        print_i64((int64_t)token_count);
        print(" rc=");
        print_i64(rc);
        print("\n");
        return AI_E_IO;
    }
    print("[ai-svc] prefill_ms=");
    print_i64((int64_t)(sys_uptime_ms() - prefill_start));
    print(" prompt_tokens=");
    print_i64((int64_t)token_count);
    print("\n");

    uint32_t emitted = 0u;
    uint32_t sample_state = 0x5355544eu;
    int final_err = AI_E_OK;
    while (emitted < max_tokens) {
        uint64_t logits_start = sys_uptime_ms();
        struct native_full_logit_context lc = {
            0u, 0u, {0}, {0}, start, timeout_ms, sample_state, 0, 0, 0 };
        rc = qwen_runtime_stream_full_logits(
            &g_native_full_hidden[(token_count - 1u) *
                                  QWEN_RUNTIME_HIDDEN_ELEMENTS],
            QWEN_RUNTIME_MAX_VOCAB_ROWS, native_full_logit_callback, &lc);
        if (rc != QWEN_STREAM_OK || lc.seen == 0u) {
            print("[ai-svc] text inference logits failed emitted=");
            print_i64((int64_t)emitted);
            print(" rc=");
            print_i64(rc);
            print(" seen=");
            print_i64((int64_t)lc.seen);
            print(" cancelled=");
            print_i64(lc.cancelled);
            print(" timed_out=");
            print_i64(lc.timed_out);
            print(" failed=");
            print_i64(lc.failed);
            print("\n");
            final_err = AI_E_IO;
            break;
        }
        print("[ai-svc] logits_ms=");
        print_i64((int64_t)(sys_uptime_ms() - logits_start));
        print(" generated_token_index=");
        print_i64((int64_t)emitted);
        print("\n");
        uint32_t cand = lc.seen < 256u ? lc.seen : 256u;
        uint32_t sel = 0u;
        rc = qwen_runtime_sample_logits(lc.candidate_logits, cand,
            cand < GEN_TOP_K ? cand : GEN_TOP_K, GEN_TEMP_Q16,
            &sample_state, &sel);
        if (rc != QWEN_STREAM_OK) {
            print("[ai-svc] text inference sampler failed rc=");
            print_i64(rc);
            print("\n");
            final_err = AI_E_IO;
            break;
        }
        sel = lc.candidate_ids[sel];
        if (sel == QWEN_RUNTIME_EOS_TOKEN) break;   /* clean end of turn */

        /* Decode just this token and stream it as a "more" chunk. Byte-level
         * tokens are whole bytes; for ASCII each is complete text. */
        uint32_t one = sel;
        uint32_t blen = 0u;
        rc = qwen_runtime_decode_tokens(&g_tokenizer, &one, 1u, g_reply_bytes,
                                        REPLY_TEXT_MAX - 1u, &blen);
        if (rc != QWEN_STREAM_OK && rc != QWEN_STREAM_LIMIT) {
            print("[ai-svc] text inference token decode failed id=");
            print_i64((int64_t)sel);
            print(" rc=");
            print_i64(rc);
            print("\n");
            final_err = AI_E_IO; break;
        }
        g_reply_bytes[blen] = 0;
        /* Accumulate this token's bytes into the turn buffer (bounded). */
        for (uint32_t b = 0u; b < blen && *turn_len < TURN_MAX - 1u; b++) {
            g_turn[(*turn_len)++] = (char)g_reply_bytes[b];
        }
        g_turn[*turn_len] = 0;
        emitted++;
        if (str_find(g_turn, *turn_len, "</tool>") >= 0) break; /* complete call */
        if (*turn_len >= TURN_MAX - 1u) break;                  /* turn buffer full */

        if (token_count + 1u >= QWEN_RUNTIME_MAX_GENERATED_TOKENS) break;
        g_native_hidden_offset = token_count * QWEN_RUNTIME_HIDDEN_ELEMENTS;
        rc = qwen_runtime_stream_bf16("model.embed_tokens.weight",
            (uint64_t)sel * QWEN_RUNTIME_HIDDEN_ELEMENTS,
            QWEN_RUNTIME_HIDDEN_ELEMENTS, native_hidden_chunk, 0);
        if (rc != QWEN_STREAM_OK) {
            print("[ai-svc] text inference next-token embedding failed id=");
            print_i64((int64_t)sel);
            print(" rc=");
            print_i64(rc);
            print("\n");
            final_err = AI_E_IO;
            break;
        }
        token_count++;
        uint64_t decode_start = sys_uptime_ms();
        rc = native_decode_layers(
            &g_native_hidden[(token_count - 1u) *
                             QWEN_RUNTIME_HIDDEN_ELEMENTS * 2u],
            &g_native_full_hidden[(token_count - 1u) *
                                  QWEN_RUNTIME_HIDDEN_ELEMENTS],
            start, timeout_ms);
        if (rc != QWEN_STREAM_OK) {
            print("[ai-svc] text inference decode layers failed token=");
            print_i64((int64_t)token_count);
            print(" rc=");
            print_i64(rc);
            print("\n");
            final_err = AI_E_IO;
            break;
        }
        print("[ai-svc] decode_ms=");
        print_i64((int64_t)(sys_uptime_ms() - decode_start));
        print(" generated_token_index=");
        print_i64((int64_t)emitted);
        print("\n");
    }
    print("[ai-svc] text inference generated_tokens=");
    print_i64((int64_t)emitted);
    print(" elapsed_ms=");
    print_i64((int64_t)(sys_uptime_ms() - start));
    print("\n");
    /* No frame is sent here: the caller (run_agentic) inspects g_turn for a tool
     * directive and decides whether to dispatch a tool or stream this as the
     * final answer. err reflects whether generation completed cleanly. */
    return final_err;
}

/* __AGENTIC_LOOP_BELOW__ */

/* The system preamble that teaches the model the ONE way to reach a real tool.
 * The live registry supplies the list — the model is never told about an ability
 * this build lacks, while mutating entries are explicitly marked for approval. */
#define SYS_PREAMBLE_HEAD \
    "<|im_start|>system\n" \
    "You are the SUTRA OS coding agent. You can call real typed tools to inspect\n" \
    "and modify the workspace. Work step by step until the requested task is\n" \
    "actually complete; do not claim an action happened until its tool result\n" \
    "says it succeeded and was verified.\n" \
    "To use a tool, output exactly: <tool>NAME|ARG1|ARG2</tool> and nothing else.\n" \
    "Use one tool directive per assistant turn. Separate arguments with '|'.\n" \
    "Literal '|' in text is written as \\| and literal backslash as \\\\.\n" \
    "Paths are absolute SUTRA paths such as /PROJECT/HELLO.PY; names may be\n" \
    "mixed case and long, but no spaces, wildcards, traversal, or trailing '/'.\n" \
    "Create a directory before files inside it. fs.write creates a new file and\n" \
    "verifies it; use fs.append for additional chunks when text exceeds 255\n" \
    "bytes. Never use or invent a shell command, tool result, or file listing.\n" \
    "After a tool runs you receive <tool_result>...</tool_result>; then call another\n" \
    "tool or give your final answer. If no tool is needed, answer directly.\n" \
    "Available tools:\n"
#define SYS_PREAMBLE_TAIL "<|im_end|>\n"
#define CHAT_ONLY_PREAMBLE \
    "<|im_start|>system\n" \
    "Answer accurately and briefly. No OS tools are available.\n"

static char g_tool_obs[AI_STR_MAX + 1];    /* observation fed back to the model */
static char g_status_line[AI_STR_MAX + 1]; /* honest progress line shown to user */

/* bounded string-builder: appends s to dst[0..cap), keeps it NUL-terminated */
static void sb_add(char *dst, uint32_t cap, uint32_t *at, const char *s)
{
    while (*s && *at + 1u < cap) dst[(*at)++] = *s++;
    dst[*at] = 0;
}

static int prompt_word_char(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
}

static int prompt_has_word(const char *prompt, const char *word)
{
    uint32_t word_len = str_len(word);
    for (uint32_t i = 0u; prompt[i]; i++) {
        if (i != 0u && prompt_word_char(prompt[i - 1u])) continue;
        uint32_t j = 0u;
        while (j < word_len && prompt[i + j]) {
            char a = prompt[i + j];
            char b = word[j];
            if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
            if (a != b) break;
            j++;
        }
        if (j == word_len && !prompt_word_char(prompt[i + j])) return 1;
    }
    return 0;
}

static int prompt_requests_tools(const char *prompt)
{
    static const char *const tool_intent_words[] = {
        "file", "files", "folder", "folders", "directory", "directories",
        "workspace", "terminal", "command", "run", "execute", "open", "read",
        "edit", "patch", "delete", "remove", "rename", "list", "grep", "find",
        "inspect", "observe", "screen", "process", "build", "compile", "project",
        "git", "repo", "repository", "web", "internet", "network", "package",
        "install", "system", "os", "error", "log", "test", "format", "debug",
        "diagnostic", "dependency", "dependencies", "implement", "modify",
        "update", "change", "create", "tool", "tools"
    };
    for (uint32_t i = 0u; i < sizeof(tool_intent_words) /
                                  sizeof(tool_intent_words[0]); i++) {
        if (prompt_has_word(prompt, tool_intent_words[i])) return 1;
    }
    return 0;
}

static int tool_name_prefix(const char *name, const char *prefix)
{
    uint32_t i = 0u;
    if (!name || !prefix) return 0;
    while (prefix[i]) {
        if (name[i] != prefix[i]) return 0;
        i++;
    }
    return 1;
}

/* Keep the published context small for focused Terminal work.  The registry
 * remains the authority; this only selects the subset relevant to the current
 * request, so the model is never told about a capability that does not exist. */
static int tool_relevant_to_prompt(const ai_tool_t *tool, const char *prompt)
{
    int file_work = 0;
    int build_work = 0;
    int process_work = 0;
    int system_work = 0;
    int vcs_work = 0;
    static const char *const file_words[] = {
        "file", "files", "folder", "folders", "directory", "directories",
        "workspace", "create", "write", "edit", "patch", "mkdir", "append",
        "rename", "delete", "remove", "open", "read", "list", "grep", "find"
    };
    static const char *const build_words[] = {
        "build", "compile", "test", "format", "debug", "project",
        "diagnostic", "error", "dependency", "dependencies"
    };
    static const char *const process_words[] = {
        "process", "terminal", "run", "execute", "command", "launch", "start", "stop"
    };
    static const char *const system_words[] = {
        "inspect", "observe", "screen", "context", "system", "os", "diagnostic"
    };
    static const char *const vcs_words[] = {
        "git", "vcs", "repo", "repository", "change", "changes", "diff"
    };
    if (!tool || !prompt) return 1;
    for (uint32_t i = 0u; i < sizeof(file_words) / sizeof(file_words[0]); i++)
        if (prompt_has_word(prompt, file_words[i])) file_work = 1;
    for (uint32_t i = 0u; i < sizeof(build_words) / sizeof(build_words[0]); i++)
        if (prompt_has_word(prompt, build_words[i])) build_work = 1;
    for (uint32_t i = 0u; i < sizeof(process_words) / sizeof(process_words[0]); i++)
        if (prompt_has_word(prompt, process_words[i])) process_work = 1;
    for (uint32_t i = 0u; i < sizeof(system_words) / sizeof(system_words[0]); i++)
        if (prompt_has_word(prompt, system_words[i])) system_work = 1;
    for (uint32_t i = 0u; i < sizeof(vcs_words) / sizeof(vcs_words[0]); i++)
        if (prompt_has_word(prompt, vcs_words[i])) vcs_work = 1;

    /* An unclassified natural-language request keeps the complete implemented
     * registry. Once intent is known, take the UNION of matching groups so a
     * request such as "create a file and build it" retains both halves. */
    if (!file_work && !build_work && !process_work && !system_work && !vcs_work)
        return 1;
    if (file_work && (tool_name_prefix(tool->name, "fs.") ||
                      tool_name_prefix(tool->name, "bin.") ||
                      tool_name_prefix(tool->name, "workspace."))) return 1;
    if (build_work && (tool_name_prefix(tool->name, "build.") ||
                       tool_name_prefix(tool->name, "test.") ||
                       tool_name_prefix(tool->name, "diagnostics.") ||
                       tool_name_prefix(tool->name, "project.") ||
                       tool_name_prefix(tool->name, "static.") ||
                       tool_name_prefix(tool->name, "format.") ||
                       tool_name_prefix(tool->name, "debug.") ||
                       tool_name_prefix(tool->name, "workspace."))) return 1;
    if (process_work && tool_name_prefix(tool->name, "process.")) return 1;
    if (system_work && tool_name_prefix(tool->name, "system.")) return 1;
    if (vcs_work && (tool_name_prefix(tool->name, "vcs.") ||
                     tool_name_prefix(tool->name, "diff."))) return 1;
    return 0;
}

static int verified_mutation_tool(uint16_t opcode)
{
    switch (opcode) {
    case AI_OP_FS_WRITE:
    case AI_OP_FS_APPEND:
    case AI_OP_FS_EDIT:
    case AI_OP_FS_PATCH:
    case AI_OP_FS_MKDIR:
    case AI_OP_FS_RENAME:
    case AI_OP_FS_DELETE:
    case AI_OP_BIN_RESTORE:
    case AI_OP_BIN_EMPTY:
        return 1;
    default:
        return 0;
    }
}

static void sb_u64(char *dst, uint32_t cap, uint32_t *at, uint64_t value)
{
    char digits[20];
    uint32_t n = 0u;
    if (value == 0u) digits[n++] = '0';
    while (value != 0u && n < sizeof(digits)) {
        digits[n++] = (char)('0' + (value % 10u));
        value /= 10u;
    }
    while (n > 0u && *at + 1u < cap) dst[(*at)++] = digits[--n];
    dst[*at] = 0;
}

static void sb_hex64(char *dst, uint32_t cap, uint32_t *at, uint64_t value)
{
    static const char hex[] = "0123456789abcdef";
    char digits[16];
    uint32_t n = 0u;
    do {
        digits[n++] = hex[value & 0xFu];
        value >>= 4;
    } while (value != 0u && n < sizeof(digits));
    while (n > 0u && *at + 1u < cap) dst[(*at)++] = digits[--n];
    dst[*at] = 0;
}

/* __DISPATCH_BELOW__ */

/* Parse and execute ONE "NAME|A|B" tool directive (the bytes between the tags).
 * Writes a real observation into obs[0..obs_cap): on success the tool's real
 * output, otherwise an honest reason it did not run. Returns 1 iff a real tool
 * actually executed. NEVER fabricates output. The dispatch route is byte-for-byte
 * the external-frame route — ai_encode -> ai_decode (path canon/validation, CRC)
 * -> ai_validate_action -> handler -> contract check — so a model-originated call
 * gets exactly the same scrutiny (and the same kernel cap re-check at syscall). */
static int dispatch_tool_call(const char *content, uint32_t clen,
                              char *obs, uint32_t obs_cap)
{
    const char *fp[1u + AI_ARG_MAX];
    uint32_t    fl[1u + AI_ARG_MAX];
    uint32_t    nf = 0u, oa = 0u;
    obs[0] = 0;
    ai_directive_split(content, clen, fp, fl, &nf);   /* pure; see ai_directive.h */
    char nm[AI_STR_MAX + 1]; field_cstr(fp[0], fl[0], nm);
    const ai_tool_t *t = (fl[0] > 0u) ? tool_by_name(fp[0], fl[0]) : 0;
    if (!t) { sb_add(obs, obs_cap, &oa, "no such tool: "); sb_add(obs, obs_cap, &oa, nm); return 0; }
    if (!t->implemented) {
        sb_add(obs, obs_cap, &oa, "tool "); sb_add(obs, obs_cap, &oa, t->name);
        sb_add(obs, obs_cap, &oa, " is not implemented in this build");
        return 0;
    }
    /* Read-only tools run straight through; implemented-but-mutating tools are
     * PROPOSED and run only after a verified operator approval (seam below). */
    int needs_approval = !tool_auto_runnable(t);
    if (nf - 1u != (uint32_t)t->n_args) {
        sb_add(obs, obs_cap, &oa, "tool "); sb_add(obs, obs_cap, &oa, t->name);
        sb_add(obs, obs_cap, &oa, ": wrong number of arguments");
        return 0;
    }
    /* __DISPATCH_RUN__ */
    char argbuf[AI_STR_MAX + 1];
    for (uint32_t k = 0u; k < (uint32_t)t->n_args; k++) {
        const char *f = fp[k + 1u]; uint32_t L = fl[k + 1u];
        switch (t->arg_types[k]) {
        case AI_T_PATH:
            if (!ai_directive_field_copy(f, L, argbuf, sizeof argbuf)) {
                sb_add(obs, obs_cap, &oa, "path argument is too long"); return 0;
            }
            ai_arg_set_str(&args[k], AI_T_PATH, argbuf); break;
        case AI_T_STR:
            if (!ai_directive_field_copy(f, L, argbuf, sizeof argbuf)) {
                sb_add(obs, obs_cap, &oa, "text argument is too long"); return 0;
            }
            ai_arg_set_str(&args[k], AI_T_STR, argbuf); break;
        case AI_T_U64: case AI_T_BOOL: {
            uint64_t v = 0u;
            if (!parse_u64_field(f, L, &v)) {
                sb_add(obs, obs_cap, &oa, "argument is not a number"); return 0;
            }
            args[k].type = (uint16_t)t->arg_types[k]; args[k].len = 8u; args[k].u = v; break;
        }
        default:
            sb_add(obs, obs_cap, &oa, "unsupported argument type"); return 0;
        }
    }
    uint32_t pseq = needs_approval ? next_proposal_seq() : 0u;
    uint32_t enc = ai_encode(AI_KIND_ACTION, pseq, t->opcode, args, (uint16_t)t->n_args,
                             g_tool_frame, sizeof g_tool_frame);
    if (enc == 0u) { sb_add(obs, obs_cap, &oa, "could not encode tool call"); return 0; }
    int rej = ai_decode(g_tool_frame, enc, &g_tool_ast);   /* path canon + CRC here */
    if (rej != AI_REJ_OK) {
        sb_add(obs, obs_cap, &oa, "rejected: "); sb_add(obs, obs_cap, &oa, ai_rej_name(rej));
        return 0;
    }
    const ai_tool_t *vt = 0;
    int vr = ai_validate_action(&g_tool_ast, SVC_CAPS, &vt);
    if (vr != AI_REJ_OK || !vt) {
        sb_add(obs, obs_cap, &oa, "rejected: "); sb_add(obs, obs_cap, &oa, ai_rej_name(vr));
        return 0;
    }
    /* PROPOSE -> APPROVE -> EXECUTE seam: a mutating tool runs ONLY after an
     * operator cryptographically approves this exact frame. Denial/timeout is an
     * honest observation to the model, never a fabricated success. */
    if (needs_approval) {
        if (!await_operator_approval(g_tool_frame, enc, g_tool_ast.seq, vt->opcode)) {
            sb_add(obs, obs_cap, &oa, "[denied by operator] "); sb_add(obs, obs_cap, &oa, vt->name);
            return 0;
        }
        print("[audit] approval result=accepted seq=");
        print_i64((int64_t)g_tool_ast.seq);
        print(" opcode=");
        print_i64((int64_t)vt->opcode);
        print("\n");
    }
    res.err = AI_E_OK; res.n_out = 0u; res.out[0] = 0;
    (void)vt->handler(g_tool_ast.args, &res);              /* real syscalls */
    (void)drain_obs(1);
    if (!ai_result_contract_ok(vt, &res)) {
        g_contract_violations++;
        sb_add(obs, obs_cap, &oa, "internal contract violation in ");
        sb_add(obs, obs_cap, &oa, vt->name);
        return 0;
    }
    if (res.err != AI_E_OK) {
        sb_add(obs, obs_cap, &oa, "error: "); sb_add(obs, obs_cap, &oa, ai_err_name(res.err));
        return 0;
    }
    sb_add(obs, obs_cap, &oa, res.n_out > 0u ? res.out : "(ok, no output)");
    return 1;
}

/* __RUN_AGENTIC_BELOW__ */

/*
 * The agentic REQUEST path. Builds a system preamble (real runnable tools) + the
 * user's prompt, then iterates: generate one assistant turn; if it contains a
 * <tool>...</tool> directive, run the real tool and feed the REAL result back as
 * a <tool_result> observation; otherwise the turn IS the answer — stream it and
 * stop. Bounded by AGENT_MAX_STEPS. Honest throughout: an unknown/mutating/bad
 * directive produces an honest error observation, never a fabricated success.
 */
static int run_agentic(const char *prompt, uint32_t seq, uint16_t opcode)
{
    uint32_t at = 0u;
    int tools_enabled = prompt_requests_tools(prompt);
    (void)emit_reply_chunk(seq, opcode, AI_E_OK, 1,
                           "[working] analyzing request");
    if (!chat_append(&at, tools_enabled ? SYS_PREAMBLE_HEAD :
                                           CHAT_ONLY_PREAMBLE)) {
        return AI_E_INVAL;
    }
    if (tools_enabled) {
        uint32_t nt = 0u; const ai_tool_t *tools = ai_tools(&nt);
        char spec[AI_ARGSPEC_MAX];
        for (uint32_t i = 0u; i < nt; i++) {
            if (!tools[i].implemented) continue;   /* don't advertise what cannot run */
            if (!tool_relevant_to_prompt(&tools[i], prompt)) continue;
            ai_argspec(&tools[i], spec, sizeof spec);
            if (!chat_append(&at, "- ") ||
                !chat_append(&at, tools[i].name) ||
                !chat_append(&at, "(") ||
                !chat_append(&at, spec) ||
                !chat_append(&at, ") ") ||
                !chat_append_tool_summary(&at, tools[i].summary)) {
                (void)emit_reply_chunk(seq, opcode, AI_E_INVAL, 0,
                                       "tool prompt exceeds context buffer");
                return AI_E_INVAL;
            }
            /* mutating tools MAY be PROPOSED; they run only after operator approval */
            if (!tool_auto_runnable(&tools[i]) &&
                !chat_append(&at, " (needs approval)")) {
                (void)emit_reply_chunk(seq, opcode, AI_E_INVAL, 0,
                                       "tool prompt exceeds context buffer");
                return AI_E_INVAL;
            }
            if (!chat_append(&at, "\n")) {
                (void)emit_reply_chunk(seq, opcode, AI_E_INVAL, 0,
                                       "tool prompt exceeds context buffer");
                return AI_E_INVAL;
            }
        }
    }
    print("[ai-svc] text inference context=");
    print(tools_enabled ? "tool-enabled\n" : "chat-only\n");
    if (!chat_append(&at, SYS_PREAMBLE_TAIL) ||
        !chat_append(&at, "<|im_start|>user\n") ||
        !chat_append_n(&at, prompt, str_len(prompt)) ||
        !chat_append(&at, "<|im_end|>\n")) {
        (void)emit_reply_chunk(seq, opcode, AI_E_INVAL, 0, "prompt too long");
        return AI_E_INVAL;
    }

    for (uint32_t step = 0u; step < AGENT_MAX_STEPS; step++) {
        uint32_t save = at;
        (void)emit_reply_chunk(seq, opcode, AI_E_OK, 1,
                               "[working] generating response");
        if (!chat_append(&at, "<|im_start|>assistant\n<think>\n\n</think>\n\n")) {
            (void)emit_reply_chunk(seq, opcode, AI_E_INVAL, 0, "conversation too long");
            return AI_E_INVAL;
        }
        uint32_t tlen = 0u;
        int gerr = generate_turn(at, &tlen,
                                 tools_enabled ? GEN_MAX_TOKENS : CHAT_MAX_TOKENS);
        if (gerr != AI_E_OK) {
            print("[ai-svc] text inference failed: ");
            print(ai_err_name(gerr));
            print("\n");
            (void)emit_reply_chunk(seq, opcode, gerr, 0,
                gerr == AI_E_INVAL ? "prompt exceeds model context window" :
                "model inference failed; see service diagnostics");
            return gerr;
        }

        const char *cnt; uint32_t cnl, keep;
        if (!ai_directive_span(g_turn, tlen, &cnt, &cnl, &keep)) {  /* no directive -> answer */
            if (!emit_text_chunked(seq, opcode, g_turn, tlen)) {
                (void)emit_reply_chunk(seq, opcode, AI_E_IO, 0,
                                       "reply delivery failed");
                return AI_E_IO;
            }
            (void)emit_reply_chunk(seq, opcode, AI_E_OK, 0, "");
            return AI_E_OK;
        }
        if (!tools_enabled) {
            (void)emit_reply_chunk(seq, opcode, AI_E_DENIED, 0,
                "OS tools were not enabled for this message; restate the request as an OS action");
            return AI_E_DENIED;
        }
        /* Serial audit of the raw model-emitted directive (escaped onto one
         * line) BEFORE any argc/capability/dispatch check runs, so an operator
         * can see exactly what the model proposed and why a refusal happened. */
        print("[ai-svc] model tool directive: ");
        for (uint32_t di = 0u; di < cnl; di++) {
            char dc = cnt[di];
            if (dc == '\n') print("\\n");
            else if (dc == '\r') print("\\r");
            else if (dc == '\\') print("\\\\");
            else if (dc >= 0x20 && dc <= 0x7e) { char one[2]; one[0] = dc; one[1] = 0; print(one); }
            else print("?");
        }
        print("\n");
        /* record the assistant turn faithfully (through the close tag), with the
         * same <think></think> prefix the turn was primed with (line 1395) so
         * multi-step history matches every primed turn — no formatting drift. */
        at = save;
        chat_append(&at, "<|im_start|>assistant\n<think>\n\n</think>\n\n");
        chat_append_n(&at, g_turn, keep);
        chat_append(&at, "<|im_end|>\n");

        int ran = dispatch_tool_call(cnt, cnl, g_tool_obs, sizeof g_tool_obs);

        uint32_t la = 0u;                            /* honest, visible progress */
        sb_add(g_status_line, sizeof g_status_line, &la, "[step ");
        sb_u64(g_status_line, sizeof g_status_line, &la, (uint64_t)step + 1u);
        sb_add(g_status_line, sizeof g_status_line, &la, "/");
        sb_u64(g_status_line, sizeof g_status_line, &la, AGENT_MAX_STEPS);
        sb_add(g_status_line, sizeof g_status_line, &la, "] ");
        sb_add(g_status_line, sizeof g_status_line, &la,
               ran && verified_mutation_tool(g_tool_ast.opcode)
                   ? "[verified] " : (ran ? "[tool ran] " : "[tool refused] "));
        sb_add(g_status_line, sizeof g_status_line, &la, g_tool_obs);
        sb_add(g_status_line, sizeof g_status_line, &la, "\n");
        (void)emit_reply_chunk(seq, opcode, AI_E_OK, 1, g_status_line);

        if (!chat_append(&at, "<|im_start|>user\n<tool_result>") ||
            !chat_append_n(&at, g_tool_obs, str_len(g_tool_obs)) ||
            !chat_append(&at, "</tool_result><|im_end|>\n")) {
            (void)emit_reply_chunk(seq, opcode, AI_E_OK, 0, "");   /* out of room: stop */
            return AI_E_OK;
        }
    }

    /* Step budget spent: take one final turn to answer from the real observations. */
    (void)emit_reply_chunk(seq, opcode, AI_E_OK, 1,
                           "[working] finalizing from verified observations");
    if (!chat_append(&at, "<|im_start|>assistant\n<think>\n\n</think>\n\n")) {
        (void)emit_reply_chunk(seq, opcode, AI_E_OK, 0, "");
        return AI_E_OK;
    }
    uint32_t tlen = 0u;
    int gerr = generate_turn(at, &tlen, GEN_MAX_TOKENS);
    if (gerr != AI_E_OK) {
        print("[ai-svc] final text inference failed: ");
        print(ai_err_name(gerr));
        print("\n");
        (void)emit_reply_chunk(seq, opcode, gerr, 0,
            gerr == AI_E_INVAL ? "prompt exceeds model context window" :
            "model inference failed; see service diagnostics");
        return gerr;
    }
    /* A tool directive after the budget is not an answer and must never be
     * displayed as if it ran. Report the bounded refusal honestly so a caller
     * can continue with a fresh request instead of believing the task finished. */
    const char *remaining; uint32_t remaining_len, remaining_keep;
    if (ai_directive_span(g_turn, tlen, &remaining, &remaining_len,
                          &remaining_keep)) {
        (void)remaining; (void)remaining_len; (void)remaining_keep;
        (void)emit_reply_chunk(seq, opcode, AI_E_BUSY, 0,
                               "agent action budget exhausted; remaining tool was not run");
        return AI_E_BUSY;
    }
    if (!emit_text_chunked(seq, opcode, g_turn, tlen)) {
        (void)emit_reply_chunk(seq, opcode, AI_E_IO, 0,
                               "reply delivery failed");
        return AI_E_IO;
    }
    (void)emit_reply_chunk(seq, opcode, AI_E_OK, 0, "");
    return AI_E_OK;
}

static void monitor_send_pending(void)
{
    if (!g_monitor_pending) return;

    uint64_t now = sys_uptime_ms();
    if (g_monitor_last_notice_ms != 0u && now >= g_monitor_last_notice_ms &&
        now - g_monitor_last_notice_ms < 30000u) return;

    uint32_t kind = g_monitor_kind;
    uint32_t pid = g_monitor_pid;
    uint32_t count = g_monitor_event_count;
    uint64_t data1 = g_monitor_data1;
    uint64_t data2 = g_monitor_data2;
    g_monitor_pending = 0;
    g_monitor_kind = 0u;
    g_monitor_event_count = 0u;
    g_monitor_last_notice_ms = now == 0u ? 1u : now;

    char fact[AI_STR_MAX + 1u];
    uint32_t fact_at = 0u;
    if (kind == 1u) {
        sb_add(fact, sizeof(fact), &fact_at,
               "Kernel blocked a capability-denied system call: pid=");
        sb_u64(fact, sizeof(fact), &fact_at, pid);
        sb_add(fact, sizeof(fact), &fact_at, " syscall=");
        sb_u64(fact, sizeof(fact), &fact_at, data1);
        sb_add(fact, sizeof(fact), &fact_at, " required_capability=0x");
        sb_hex64(fact, sizeof(fact), &fact_at, data2);
    } else {
        sb_add(fact, sizeof(fact), &fact_at,
               "A process exited with nonzero status: pid=");
        sb_u64(fact, sizeof(fact), &fact_at, pid);
        sb_add(fact, sizeof(fact), &fact_at, " status=");
        sb_u64(fact, sizeof(fact), &fact_at, data1);
    }
    if (count > 1u) {
        sb_add(fact, sizeof(fact), &fact_at, " additional_events=");
        sb_u64(fact, sizeof(fact), &fact_at, count - 1u);
    }

    if (!g_model_ready || !g_tokenizer_ready) {
        sb_add(fact, sizeof(fact), &fact_at,
               ". AI analysis unavailable because the model or tokenizer is not ready.");
        (void)notify_desktop(fact);
        return;
    }

    g_chat[0] = 0;
    uint32_t at = 0u;
    if (!chat_append(&at,
        "<|im_start|>system\n"
        "You are SUTRA OS's background monitor. Analyze only the supplied "
        "kernel facts and context. Do not call or propose tools, and do not "
        "claim an attack or that the system is safe without evidence. Give a "
        "brief, cautious notification explaining what happened and one safe "
        "next step for the user.\n<|im_end|>\n"
        "<|im_start|>user\nObserved event: ") ||
        !chat_append(&at, fact) ||
        !chat_append(&at, "\nCurrent screen-change metadata: ")) {
        notify_desktop("SUTRA monitor observed an event, but could not build its analysis request.");
        return;
    }

    (void)ai_h_sys_screen(0, &res);
    if (!chat_append(&at, res.out) ||
        !chat_append(&at, "\nRecent OS context: ")) {
        notify_desktop("SUTRA monitor observed an event, but its context exceeded the request limit.");
        return;
    }
    (void)ai_h_sys_context(0, &res);
    if (!chat_append(&at, res.out) ||
        !chat_append(&at, "\n<|im_end|>\n")) {
        notify_desktop("SUTRA monitor observed an event, but its context exceeded the request limit.");
        return;
    }

    uint32_t text_len = 0u;
    int inference = generate_turn(at, &text_len, MONITOR_MAX_TOKENS);
    if (inference != AI_E_OK) {
        print("[ai-svc] proactive analysis failed: ");
        print(ai_err_name(inference));
        print("\n");
        notify_desktop("SUTRA monitor detected an OS event, but model analysis failed; no action was taken.");
        return;
    }
    if (text_len == 0u || str_find(g_turn, text_len, "<tool>") >= 0) {
        print("[ai-svc] proactive response empty or action-shaped; no action dispatched\n");
        notify_desktop("SUTRA monitor detected an OS event; the model did not return a safe text-only explanation.");
        return;
    }

    int previous_xport = g_reply_xport;
    g_reply_xport = AI_XPORT_IPC;
    int sent = emit_text_chunked(0u, 0u, g_turn, text_len);
    if (sent) sent = emit_reply_chunk(0u, 0u, AI_E_OK, 0, "");
    g_reply_xport = previous_xport;
    if (!sent) print("[ai-svc] proactive Chat message delivery failed\n");
}


/* Encode from `args` and hand the frame to the kernel. Reports the REAL failure —
 * an encoder refusal and a short write are different things and are named as
 * such. Returns 1 only if the whole frame reached the bridge. */
static int send_frame(uint16_t kind, uint32_t seq, uint16_t opcode, uint16_t n)
{
    uint32_t len = ai_encode(kind, seq, opcode, args, n, tx, sizeof(tx));
    if (len == 0u) {
        print("[ai-svc] encoder refused to build kind=");
        print_i64((int64_t)kind);
        print(" (frame NOT sent)\n");
        return 0;
    }

    /* Route to the transport the request came in on. IPC replies go back to the
     * desktop over CH_AI_RES as chunks; COM2 replies go to the host bridge. The
     * frame bytes and the security decisions behind them are identical either way
     * — only the wire differs. */
    if (g_reply_xport == AI_XPORT_IPC) {
        if (ai_ipc_send_frame(CH_AI_RES, tx, len)) { return 1; }
        print("[ai-svc] IPC reply send failed kind=");
        print_i64((int64_t)kind);
        print(" (desktop not draining CH_AI_RES?)\n");
        return 0;
    }

    int64_t w = sys_ai_send(tx, len);
    if (w == (int64_t)len) { return 1; }
    if (w == -19) { g_com2_absent = 1; }   /* -ENODEV: no host bridge — normal for the desktop */
    print("[ai-svc] send failed kind=");
    print_i64((int64_t)kind);
    print(" wrote=");
    print_i64(w);
    print(" of ");
    print_i64((int64_t)len);
    print(w == -19 ? " (-ENODEV: no host bridge attached)\n" : "\n");
    return 0;
}

/* ---- startup: real framebuffer, real context ---------------------------------
 * SUTRA Vision needs a packed 32bpp framebuffer to index. If the geometry is not
 * that, or the map fails, vision is NOT enabled and system.screen will refuse with
 * AI_E_UNSUPPORTED — the service degrades honestly instead of diffing a buffer it
 * does not understand. The whole service still runs: only the one tool is out. */
static int vision_setup(void)
{
    struct fb_info fb;
    if (sys_get_fb_info(&fb) != 0) {
        print("[ai-svc] vision: no fb info from the kernel\n");
        return 0;
    }
    print("[ai-svc] fb w=");
    print_i64((int64_t)fb.width);
    print(" h=");
    print_i64((int64_t)fb.height);
    print(" pitch=");
    print_i64((int64_t)fb.pitch);
    print(" bpp=");
    print_i64((int64_t)fb.bpp);
    print("\n");
    if (fb.bpp != 32u || fb.width == 0u || fb.pitch != fb.width * 4u) {
        print("[ai-svc] vision: fb is not packed 32bpp — system.screen stays off\n");
        return 0;
    }
    uint64_t map = sys_mmap_fb();
    if (map == 0u || (int64_t)map < 0) {
        print("[ai-svc] vision: sys_mmap_fb refused -> ");
        print_i64((int64_t)map);
        print("\n");
        return 0;
    }
    vision_init((uint32_t *)map, (int)fb.width, (int)fb.height);
    vision_snapshot();          /* baseline = what is really on screen right now */
    print("[ai-svc] vision: real framebuffer mapped and snapshotted\n");
    return 1;
}

/* ---- publish: the tool list, generated from the registry ----------------------
 * The host learns what this OS can do from the OS itself, including `implemented`
 * and the declared capabilities. A tool that ai_tools.c marks unimplemented is
 * published as unimplemented — the model is told the truth about its own reach.
 *
 * Seven args, in this fixed order: name, implemented, required_caps, summary, the
 * input schema from ai_argspec(), and the contract word from ai_contract_word()
 * (output shape, verification tool, real failure set — ai/schema/sutra_ast_v1.md
 * §3.1), followed by the packed mutation policy word. Both schemas are published rather than left to the host to guess: a
 * guessed argument shape would be a prompt that asks the model for frames
 * ai_validate_action() rejects, and a guessed failure set would tell the model
 * outcomes this OS does not actually produce. */
static int publish_tools(uint32_t n_tools)
{
    const ai_tool_t *t = ai_tools(0);
    uint32_t sent = 0u;
    for (uint32_t i = 0; i < n_tools; i++) {
        char spec[AI_ARGSPEC_MAX];
        ai_argspec(&t[i], spec, AI_ARGSPEC_MAX);
        ai_arg_set_str(&args[0], AI_T_STR, t[i].name);
        arg_u64(&args[1], (uint64_t)t[i].implemented);
        arg_u64(&args[2], t[i].required_caps);
        ai_arg_set_str(&args[3], AI_T_STR, t[i].summary);
        ai_arg_set_str(&args[4], AI_T_STR, spec);
        arg_u64(&args[5], ai_contract_word(&t[i]));
        arg_u64(&args[6], ai_policy_word(&t[i]));
        if (!send_frame(AI_KIND_TOOLS, 2u + i, t[i].opcode, 7)) { break; }
        sent++;
    }
    print("[ai-svc] published ");
    print_i64((int64_t)sent);
    print(" of ");
    print_i64((int64_t)n_tools);
    print(" tools\n");
    return sent == n_tools;
}

/* ---- one frame from the host --------------------------------------------------
 * Returns 0 only for a clean CANCEL. A bad frame is answered and the session
 * continues: a malformed action is the host's problem, not a reason to tear down a
 * working pipe — and the ERROR frame it gets back names the real reason. */
static int handle_frame(uint32_t len)
{
    const uint8_t *native_packet;
    uint32_t native_len;
    if (native_packet_view(rx, len, &native_packet, &native_len)) {
        return handle_native_frame(native_packet, native_len);
    }
    int rej = ai_decode(rx, len, &ast);
    if (rej != AI_REJ_OK) {
        print("[ai-svc] REJECTED ");
        print_i64((int64_t)len);
        print("-byte frame: ");
        print(ai_rej_name(rej));
        print("\n");
        arg_u64(&args[0], (uint64_t)rej);
        ai_arg_set_str(&args[1], AI_T_STR, ai_rej_name(rej));
        /* seq=0: the frame did not decode, so nothing inside it — its seq
         * included — is trustworthy enough to echo back. */
        (void)send_frame(AI_KIND_ERROR, 0u, 0u, 2);
        return 1;
    }

    if (ast.kind == AI_KIND_CANCEL) {
        print("[ai-svc] CANCEL received: closing the session\n");
        return 0;
    }

    if (ast.kind == AI_KIND_APPROVAL) {
        if (!approval_ingest(&ast)) {
            print("[audit] approval result=reject_malformed\n");
            arg_u64(&args[0], (uint64_t)AI_REJ_ARGLEN);
            ai_arg_set_str(&args[1], AI_T_STR, "approval");
            (void)send_frame(AI_KIND_ERROR, ast.seq, ast.opcode, 2);
            return 1;
        }
        print("[audit] approval result=received seq=");
        print_i64((int64_t)g_approval_seq);
        print(" opcode=");
        print_i64((int64_t)g_approval_opcode);
        print("\n");
        return 1;
    }

    /* A kind=6 ERROR frame is the HOST telling us its half failed — no model
     * configured, load failed, inference timed out, output was malformed. It is a
     * report, never a request: nothing is dispatched, no tool runs, and no answer
     * is invented to fill the gap. The service logs the host's real code and its
     * detail string and keeps serving, so an operator (and the acceptance test)
     * sees the true reason the request produced no action.
     *
     * The detail string is untrusted host text, but ai_decode() has already proved
     * every byte is printable ASCII (0x20-0x7E — see ai_ast.c), so it cannot forge
     * a log line or smuggle control characters into the serial log. Printed
     * verbatim on ONE line, attributed to the host. */
    if (ast.kind == AI_KIND_ERROR) {
        print("[ai-svc] HOST ERROR code=");
        print_i64((ast.n_args > 0u && ast.args[0].type == AI_T_U64)
                      ? (int64_t)ast.args[0].u : -1);
        print(" detail='");
        if (ast.n_args > 1u && ast.args[1].type == AI_T_STR) { print(ast.args[1].s); }
        print("' -> no action taken, nothing fabricated\n");
        return 1;
    }

    /* A kind=3 REQUEST is a FREE-TEXT PROMPT, not an action. The only honest thing
     * to do with it is run it through the model to obtain an ACTION frame, which
     * then takes the exact same ai_validate_action -> handler -> kernel-cap path as
     * any other action. There is no shortcut where a prompt string turns into a
     * syscall: the AST is the only route, so a REQUEST never dispatches a tool here.
     *
     * Until the finalized SUTRA model + on-guest tokenizer are provisioned,
     * g_model_ready is 0 and there is no inference to produce that ACTION. We say so
     * — AI_E_UNSUPPORTED with a plain reason — and fabricate nothing. When the model
     * is later provisioned this branch grows the real inference call; the security
     * chain below is unchanged, which is the whole point of wiring it now. */
    if (ast.kind == AI_KIND_REQUEST) {
        const char *prompt = (ast.n_args > 0u && ast.args[0].type == AI_T_STR)
                             ? ast.args[0].s : "";
        print("[ai-svc] REQUEST prompt='");
        print(prompt);
        print("' xport=");
        print(g_reply_xport == AI_XPORT_IPC ? "ipc" : "com2");
        print("\n");
        /* All REQUEST replies use the streaming protocol (one final frame for the
         * short/honest-refusal cases; many "more" frames then a final for a real
         * generated reply). No fabrication: an absent model or tokenizer, or an
         * inference error, is reported honestly. */
        if (!g_model_ready) {
            print("[ai-svc] model unavailable -> REQUEST answered honestly, no action\n");
            (void)emit_reply_chunk(ast.seq, ast.opcode, AI_E_UNSUPPORTED, 0,
                "model unavailable: provision the SUTRA model to enable inference");
            return 1;
        }
        if (!g_tokenizer_ready) {
            print("[ai-svc] model ready but tokenizer tables (/TOKENIZR.BIN) not provisioned\n");
            (void)emit_reply_chunk(ast.seq, ast.opcode, AI_E_UNSUPPORTED, 0,
                "tokenizer unavailable: provision /TOKENIZR.BIN to enable chat");
            return 1;
        }
        {
            int inf = run_agentic(prompt, ast.seq, ast.opcode);
            print("[ai-svc] REQUEST inference streamed, final err=");
            print(ai_err_name(inf));
            print("\n");
            return 1;
        }
    }

    const ai_tool_t *candidate = ai_tool_find(ast.opcode);
    const ai_tool_t *t = 0;
    int vr = ai_validate_action(&ast, SVC_CAPS, &t);
    if (vr != AI_REJ_OK) {
        if (candidate && candidate->risk_class != AI_RISK_READ_ONLY) {
            print("[audit] mutation tool=");
            print(candidate->name);
            print(" class=");
            print_i64((int64_t)candidate->risk_class);
            print(" confirmation=");
            print_i64((int64_t)candidate->requires_confirmation);
            print(" result=reject_");
            print(ai_rej_name(vr));
            print("\n");
        }
        print("[ai-svc] REFUSED kind=");
        print_i64((int64_t)ast.kind);
        print(" opcode=");
        print_i64((int64_t)ast.opcode);
        print(": ");
        print(ai_rej_name(vr));
        print("\n");
        arg_u64(&args[0], (uint64_t)vr);
        ai_arg_set_str(&args[1], AI_T_STR, ai_rej_name(vr));
        (void)send_frame(AI_KIND_ERROR, ast.seq, ast.opcode, 2);
        return 1;
    }

    if (t->requires_confirmation) {
        if (!approval_check(rx, len, ast.seq, ast.opcode)) {
            print("[audit] approval result=reject_auth seq=");
            print_i64((int64_t)ast.seq);
            print(" opcode=");
            print_i64((int64_t)ast.opcode);
            print("\n");
            arg_u64(&args[0], (uint64_t)AI_REJ_NOCAPS);
            ai_arg_set_str(&args[1], AI_T_STR, "approval");
            (void)send_frame(AI_KIND_ERROR, ast.seq, ast.opcode, 2);
            return 1;
        }
        print("[audit] approval result=accepted seq=");
        print_i64((int64_t)ast.seq);
        print(" opcode=");
        print_i64((int64_t)ast.opcode);
        print("\n");
    }

    /* ACT, then OBSERVE AGAIN. The ring is deliberately NOT drained first: the
     * model's own OBSERVE step is the system.observe tool, and a pre-emptive drain
     * here would leave it nothing real to find. So `delta` is the number of REAL
     * kernel events waiting once the action finished — the kernel does not record
     * causality, so it is reported as a count, never claimed to be caused by this
     * action alone. Every event still lands in the Context engine on the way. */
    res.err   = AI_E_OK;
    res.n_out = 0u;
    res.out[0] = 0;
    int e = t->handler(ast.args, &res);      /* real syscalls, real errors        */
    uint32_t delta = drain_obs(1);           /* what the kernel really recorded   */

    /* Every non-read-only action gets an explicit audit event after the handler
     * returns. The event records the registry decision and real result, while the
     * handler result carries content hashes for file mutations. This is separate
     * from kernel capability-denial logging: an authorized mutation must be
     * auditable too. */
    if (t->risk_class != AI_RISK_READ_ONLY) {
        print("[audit] mutation tool=");
        print(t->name);
        print(" class=");
        print_i64((int64_t)t->risk_class);
        print(" confirmation=");
        print_i64((int64_t)t->requires_confirmation);
        print(" result=");
        print(ai_err_name(res.err));
        print("\n");
    }

    /* The handler contract is "return what you put in res.err". A mismatch is a
     * bug in the handler, and it is said out loud rather than papered over. */
    if (e != res.err) {
        print("[ai-svc] BUG: handler return/result mismatch for ");
        print(t->name);
        print("\n");
    }

    /* ENFORCE THE PUBLISHED CONTRACT AGAINST OURSELVES. The host was told this
     * tool's failure set and output shape (ai_contract_word above); if the handler
     * just produced something outside them, the registry and the implementation
     * disagree and the model is holding a false description of this OS. That is a
     * SUTRA bug, not a bad frame, so it is named, counted, and fails the session
     * verdict — a result that contradicts its own declaration is never allowed to
     * pass for a normal outcome. The real code and text are still sent: the caller
     * gets the truth about what happened, not a substitute. */
    if (!ai_result_contract_ok(t, &res)) {
        g_contract_violations++;
        print("[ai-svc] CONTRACT VIOLATION: ");
        print(t->name);
        print(" returned err=");
        print(ai_err_name(res.err));
        print(" (undeclared, or output shape != declared)\n");
    }

    print("[ai-svc] act op=");
    print_i64((int64_t)ast.opcode);
    print(" tool=");
    print(t->name);
    print(" err=");
    print(ai_err_name(res.err));
    print(" obs_delta=");
    print_i64((int64_t)delta);
    print(" out='");
    print(res.out);
    print("'\n");

    arg_u64(&args[0], (uint64_t)res.err);
    arg_u64(&args[1], (uint64_t)delta);
    uint16_t n = 2u;
    /* The schema has no zero-length string, so an empty result carries two args
     * rather than an empty third one. */
    if (res.n_out > 0u) {
        ai_arg_set_str(&args[2], AI_T_STR, res.out);
        n = 3u;
    }
    (void)send_frame(AI_KIND_RESULT, ast.seq, ast.opcode, n);
    return 1;
}

#ifdef QWEN_KV_VERIFY
/* Opt-in correctness gate (never in production builds). Proves the incremental
 * KV-cache decode produces the SAME final-norm hidden as a full recompute of
 * the whole sequence — i.e. the O(1) decode is bit-identical to O(n) prefill.
 * Build with EXTRA_USER_CFLAGS=-DQWEN_KV_VERIFY=1, read "KV CACHE VERIFY" from
 * serial, then rebuild without the flag for real use. */
static int32_t g_verify_ref0[QWEN_RUNTIME_HIDDEN_ELEMENTS];
static int32_t g_verify_ref1[QWEN_RUNTIME_HIDDEN_ELEMENTS];
static int32_t g_verify_dec[QWEN_RUNTIME_HIDDEN_ELEMENTS];
static void native_verify_kv_cache(void)
{
    const uint32_t tok_a = 0u;
    const uint32_t tok_b = 1u;
    print("[ai-svc] KV CACHE VERIFY start\n");
    g_native_hidden_offset = 0u;
    if (qwen_runtime_stream_bf16("model.embed_tokens.weight",
            (uint64_t)tok_a * QWEN_RUNTIME_HIDDEN_ELEMENTS,
            QWEN_RUNTIME_HIDDEN_ELEMENTS, native_hidden_chunk, 0)
                != QWEN_STREAM_OK) { print("[ai-svc] KV VERIFY embed A fail\n"); return; }
    g_native_hidden_offset = QWEN_RUNTIME_HIDDEN_ELEMENTS;
    if (qwen_runtime_stream_bf16("model.embed_tokens.weight",
            (uint64_t)tok_b * QWEN_RUNTIME_HIDDEN_ELEMENTS,
            QWEN_RUNTIME_HIDDEN_ELEMENTS, native_hidden_chunk, 0)
                != QWEN_STREAM_OK) { print("[ai-svc] KV VERIFY embed B fail\n"); return; }

    /* Reference: batched recompute of [A,B]. Keep both positions' final-norm. */
    qwen_runtime_stream_reset();
    if (qwen_runtime_stream_all_layers_controlled(g_native_hidden, 2u,
            g_native_full_hidden, 0, 0) != QWEN_STREAM_OK) {
        print("[ai-svc] KV VERIFY reference fail\n"); return;
    }
    for (uint32_t i = 0u; i < QWEN_RUNTIME_HIDDEN_ELEMENTS; i++) {
        g_verify_ref0[i] = g_native_full_hidden[i];
        g_verify_ref1[i] = g_native_full_hidden[QWEN_RUNTIME_HIDDEN_ELEMENTS + i];
    }

    /* Incremental: prefill [A] alone, then decode B from the cache. */
    qwen_runtime_stream_reset();
    if (qwen_runtime_stream_all_layers_controlled(g_native_hidden, 1u,
            g_native_full_hidden, 0, 0) != QWEN_STREAM_OK) {
        print("[ai-svc] KV VERIFY prefill fail\n"); return;
    }
    /* pos0: batched[A,B] position 0 vs single[A]. Both attend only to token A,
     * so they MUST match unless the batched inner loop corrupts position 0. */
    {
        uint32_t m0 = QWEN_RUNTIME_HIDDEN_ELEMENTS;
        for (uint32_t i = 0u; i < QWEN_RUNTIME_HIDDEN_ELEMENTS; i++)
            if (g_verify_ref0[i] != g_native_full_hidden[i]) { m0 = i; break; }
        print("[ai-svc] KV CACHE VERIFY batched-pos0 match=");
        print_i64(m0 == QWEN_RUNTIME_HIDDEN_ELEMENTS ? 1 : 0);
        if (m0 != QWEN_RUNTIME_HIDDEN_ELEMENTS) {
            print(" first_mismatch="); print_i64((int64_t)m0);
            print(" batched="); print_i64((int64_t)g_verify_ref0[m0]);
            print(" single="); print_i64((int64_t)g_native_full_hidden[m0]);
        }
        print("\n");
    }
    if (qwen_runtime_decode_step_controlled(
            &g_native_hidden[QWEN_RUNTIME_HIDDEN_ELEMENTS * 2u],
            g_verify_dec, 0, 0) != QWEN_STREAM_OK) {
        print("[ai-svc] KV VERIFY decode fail\n"); return;
    }
    {
        uint32_t m1 = QWEN_RUNTIME_HIDDEN_ELEMENTS;
        for (uint32_t i = 0u; i < QWEN_RUNTIME_HIDDEN_ELEMENTS; i++)
            if (g_verify_ref1[i] != g_verify_dec[i]) { m1 = i; break; }
        print("[ai-svc] KV CACHE VERIFY decode-vs-batched match=");
        print_i64(m1 == QWEN_RUNTIME_HIDDEN_ELEMENTS ? 1 : 0);
        if (m1 != QWEN_RUNTIME_HIDDEN_ELEMENTS) {
            print(" first_mismatch="); print_i64((int64_t)m1);
            print(" ref="); print_i64((int64_t)g_verify_ref1[m1]);
            print(" dec="); print_i64((int64_t)g_verify_dec[m1]);
        }
        print("\n");
    }
    qwen_runtime_restart();
}
#endif

void _start(void)
{
    print("\n[ai-svc] startup (/AI_SVC.ELF, capabilities from policy)\n");
    print("[ai-svc] SUTRA AI Service up\n");
    /*
     * Probe storage before the approval gate.  This gives an unprovisioned
     * boot a deterministic model-disk diagnostic instead of silently
     * conflating "no package mounted" with "approval not provisioned".
     */
    int model_ready = qwen_runtime_probe();
    g_model_ready = model_ready;
    if (model_ready) {
        print("[ai-svc] model package present (production marker)\n");
        /* Load the on-guest tokenizer so text REQUESTs can actually be
         * tokenized/detokenized. Absence is not fatal — the REQUEST path
         * reports it honestly rather than faking a reply. */
        g_tokenizer_ready = load_tokenizer_tables();
        print(g_tokenizer_ready
              ? "[ai-svc] tokenizer tables loaded (/TOKENIZR.BIN) — chat enabled\n"
              : "[ai-svc] tokenizer tables absent (/TOKENIZR.BIN) — chat returns UNSUPPORTED\n");
    } else {
        print("[ai-svc] model package unavailable (native inference disabled)\n");
    }

    /*
     * This is deliberately a file-selected test mode, not an environment
     * variable or a COM2 fallback. A normal deployment does not contain
     * /AI.LOC, so the existing approval, HELLO, tool publication, and bridge
     * protocol remain unchanged. The fixture executable reads QWENFIX.BF1
     * through the same bounded guest VFS path as the standalone proof.
     */
    if (local_fixture_requested()) {
        print("[ai-svc] LOCAL TEST MODE: bounded fixture inference; COM2 disabled\n");
        print("[ai-svc] FIXTURE INFERENCE (not production model inference)\n");
        if (qwen_runtime_fixture_infer()) {
            print("[ai-svc] LOCAL FIXTURE INFERENCE PASS token=1 logits=1,2\n");
            service_exit(VERDICT_OK, "fixture-complete");
        }
        print("[ai-svc] LOCAL FIXTURE INFERENCE FAIL\n");
        service_exit(VERDICT_FAIL, "fixture-failed");
    }

    /*
     * The approval secret is provisioned into the VM's data disk by the
     * deployment build, never compiled into this ELF.  Missing, short, or
     * oversized files fail closed before HELLO, so an unprovisioned guest
     * cannot accidentally accept approvals authenticated by a development key.
     */
    g_approval_key_ready = load_approval_key();
    if (!g_approval_key_ready) {
        notify_desktop(model_ready
            ? "AI service could not start: the approval key is not provisioned."
            : "AI service could not start: the approval key and model package are not provisioned.");
        print(model_ready
              ? "[ai-svc] AI-SERVICE FAIL (approval key not provisioned; model package detected)\n"
              : "[ai-svc] AI-SERVICE FAIL (approval key/model package not provisioned)\n");
        service_exit(VERDICT_FAIL, "provisioning-failed");
    }

    /* H9: AI-service capability boundary test. Prove CAP_INPUT is denied. */
    struct gui_event dummy_event;
    g_ignore_cap_probe = 1;
    if (sys_read_event(&dummy_event) == -1) { /* -BUDDY_EPERM */
        print("[ai-svc] CAP_INPUT boundary verified (sys_read_event denied)\n");
    } else {
        print("[ai-svc] CAP_INPUT boundary FAILED (sys_read_event NOT denied)\n");
    }

    ctx_init();
    ai_exec_set_vision_ready(vision_setup());

    uint32_t boot_events = drain_obs(0);
    print("[ai-svc] context primed from ");
    print_i64((int64_t)boot_events);
    print(" real kernel event(s)\n");
    g_ignore_cap_probe = 0;
    if (!model_ready) {
        notify_desktop("SUTRA Chat started, but the model package is unavailable. Attach or provision the model disk to enable inference.");
    } else if (!g_tokenizer_ready) {
        notify_desktop("SUTRA Chat started, but tokenizer data is unavailable. Text inference cannot run until the model disk is repaired.");
    } else {
        notify_desktop("SUTRA Chat started automatically. The model package and tokenizer are available; a prompt will verify inference.");
    }

    uint32_t n_tools = 0u;
    (void)ai_tools(&n_tools);
    g_challenge = rdtsc() ^ (uint64_t)(uintptr_t)&g_challenge;
    char banner[AI_STR_MAX + 1u];
    make_banner(banner);
    ai_arg_set_str(&args[0], AI_T_STR, banner);
    arg_u64(&args[1], (uint64_t)n_tools);
    /* HELLO/TOOLS is the COM2 host-bridge handshake. If no bridge is attached
     * (-ENODEV → g_com2_absent), that is the normal guest-desktop / VirtualBox
     * case: skip the handshake and go resident to serve the desktop over IPC —
     * the model runs boot→shutdown without a host connection. A handshake that
     * fails for ANY OTHER reason while a bridge IS present stays fatal. */
    if (!send_frame(AI_KIND_HELLO, 1u, 0u, 2)) {
        if (!g_com2_absent) {
            print("[ai-svc] AI-SERVICE FAIL (HELLO never reached the bridge)\n");
            service_exit(VERDICT_FAIL, "hello-failed");
        }
        print("[ai-svc] no host bridge (COM2) — resident for guest IPC only\n");
    } else {
        print("[ai-svc] HELLO sent, tools=");
        print_i64((int64_t)n_tools);
        print("\n");
        if (!publish_tools(n_tools)) {
            print("[ai-svc] AI-SERVICE FAIL (tool list incomplete)\n");
            service_exit(VERDICT_FAIL, "tool-publication-failed");
        }
    }

#ifdef QWEN_KV_VERIFY
    native_verify_kv_cache();
#endif

    /*
     * Production mode is a resident service.  The poll remains bounded (one
     * paced receive attempt per iteration), but idleness and frame count are
     * not lifetime limits: a host may connect later and may keep using the
     * service until it sends CANCEL or the bridge reports a fatal error.
     */
    uint32_t idle = 0u;
    uint64_t handled = 0u;
    int cancelled = 0;
    int fatal = 0;
    ai_ipc_reasm_init(&g_ipc_reasm);
    for (;;) {
        /* SOURCE 1: the guest desktop over CH_AI_REQ (non-blocking). A completed
         * frame reassembles into g_ipc_reasm.buf; copy it into rx (the buffer
         * handle_frame already reads) and dispatch with replies routed back over
         * IPC. Serviced before COM2 so a local prompt is never starved by an idle
         * bridge, and it shares the SAME handle_frame — one validation path, two
         * wires. */
        int32_t iframe = ai_ipc_poll_frame(CH_AI_REQ, &g_ipc_reasm);
        if (iframe > 0) {
            for (int32_t k = 0; k < iframe; k++) { rx[k] = g_ipc_reasm.buf[k]; }
            ai_ipc_reasm_init(&g_ipc_reasm);
            handled++;
            g_reply_xport = AI_XPORT_IPC;
            print("[ai-svc] IPC frame received bytes=");
            print_i64((int64_t)iframe);
            print("\n");
            if (!handle_frame((uint32_t)iframe)) { cancelled = 1; break; }
            continue;   /* drain the desktop channel greedily before touching COM2 */
        }

        /* SOURCE 2: the host bridge over COM2 (non-blocking, existing path). */
        g_reply_xport = AI_XPORT_COM2;
        int64_t got = sys_ai_recv(rx, sizeof(rx));
        if (got == 0 || got == -19) {
            /* got==0: bridge attached, nothing waiting. got==-19 (-ENODEV): no
             * bridge at all — the normal guest-desktop case. Neither is an exit
             * condition; idle and keep serving CH_AI_REQ. */
            if (got == -19) { g_com2_absent = 1; }
            if (idle != UINT32_MAX) { idle++; }
            (void)drain_obs(1);
            monitor_send_pending();
            idle_gap();          /* bounded poll pacing; never an exit condition */
            continue;
        }
        if (got < 0) {
            print("[ai-svc] sys_ai_recv error ");
            print_i64(got);
            print("\n");
            fatal = 1;
            break;
        }
        handled++;
        print("[ai-svc] bridge frame received bytes=");
        print_i64(got);
        print("\n");
        if (!handle_frame((uint32_t)got)) { cancelled = 1; break; }
    }

    print("[ai-svc] session: frames=");
    print_i64((int64_t)handled);
    print(" idle_rounds=");
    print_i64((int64_t)idle);
    print(" obs_poll_faults=");
    print_i64((int64_t)g_obs_faults);
    print(" contract_violations=");
    print_i64((int64_t)g_contract_violations);
    print("\n");

    if (cancelled && g_obs_faults == 0u && g_contract_violations == 0u) {
        print("[ai-svc] AI-SERVICE OK\n");
        service_exit(VERDICT_OK, "cancelled");
    }
    print("[ai-svc] AI-SERVICE FAIL\n");
    service_exit(VERDICT_FAIL, fatal ? "bridge-fatal" : "session-failed");
}
