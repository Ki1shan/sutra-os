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
 * No model runs here, and this file never invents one: it speaks the schema to
 * whatever is on the far side of COM2. Today that is a labelled test driver
 * (tests/integration/v0.8_ai_service_test.py); the model adapter is a later step
 * and does not change one line of this file. If the bridge is absent the service
 * says so and exits non-zero rather than pretending to serve.
 *
 * Spawned by a launcher INIT (user/ai_init.c) deliberately, NOT run as INIT: that
 * way its authority is the kernel's policy_caps_for_path("/AI_SVC.ELF") & parent
 * caps, exactly like any other SUTRA service, instead of INIT's structural CAP_ALL.
 *
 * Exit code: 77 = the host closed the session cleanly (CANCEL); 33 = anything else.
 */

#include "gui.h"        /* fb_info, sys_get_fb_info, sys_mmap_fb, sys_yield, sys_exit */
#include "ai_ast.h"
#include "ai_tools.h"
#include "sutra.h"
#include "../kernel/security/capability.h"

#define SC_AI_SEND   17u
#define SC_AI_RECV   18u

#define VERDICT_OK   77
#define VERDICT_FAIL 33

/* Bounded by construction: a host that stops talking must end the session, and a
 * host that talks forever must not keep this process alive forever. */
#define IDLE_MAX     3000u      /* paced recv rounds for the WHOLE session       */
#define REQ_MAX      64u        /* frames handled before the service retires     */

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

static void arg_u64(ai_arg_t *a, uint64_t v)
{
    a->type = AI_T_U64;
    a->len  = 8u;
    a->u    = v;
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
static uint32_t drain_obs(void)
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
        n++;
    }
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
    int64_t w = sys_ai_send(tx, len);
    if (w == (int64_t)len) { return 1; }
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
 * Six args, in this fixed order: name, implemented, required_caps, summary, the
 * input schema from ai_argspec(), and the contract word from ai_contract_word()
 * (output shape, verification tool, real failure set — ai/schema/sutra_ast_v1.md
 * §3.1). Both schemas are published rather than left to the host to guess: a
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
        if (!send_frame(AI_KIND_TOOLS, 2u + i, t[i].opcode, 6)) { break; }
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

    const ai_tool_t *t = 0;
    int vr = ai_validate_action(&ast, SVC_CAPS, &t);
    if (vr != AI_REJ_OK) {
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
    uint32_t delta = drain_obs();            /* what the kernel really recorded   */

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

void _start(void)
{
    print("\n[ai-svc] SUTRA AI Service up (/AI_SVC.ELF, capabilities from policy)\n");

    /* H9: AI-service capability boundary test. Prove CAP_INPUT is denied. */
    struct gui_event dummy_event;
    if (sys_read_event(&dummy_event) == -1) { /* -BUDDY_EPERM */
        print("[ai-svc] CAP_INPUT boundary verified (sys_read_event denied)\n");
    } else {
        print("[ai-svc] CAP_INPUT boundary FAILED (sys_read_event NOT denied)\n");
    }

    ctx_init();
    ai_exec_set_vision_ready(vision_setup());

    uint32_t boot_events = drain_obs();
    print("[ai-svc] context primed from ");
    print_i64((int64_t)boot_events);
    print(" real kernel event(s)\n");

    uint32_t n_tools = 0u;
    (void)ai_tools(&n_tools);
    ai_arg_set_str(&args[0], AI_T_STR, "sutra-ai-service ast-v1");
    arg_u64(&args[1], (uint64_t)n_tools);
    if (!send_frame(AI_KIND_HELLO, 1u, 0u, 2)) {
        print("[ai-svc] AI-SERVICE FAIL (HELLO never reached the bridge)\n");
        sys_exit(VERDICT_FAIL);
    }
    print("[ai-svc] HELLO sent, tools=");
    print_i64((int64_t)n_tools);
    print("\n");
    if (!publish_tools(n_tools)) {
        print("[ai-svc] AI-SERVICE FAIL (tool list incomplete)\n");
        sys_exit(VERDICT_FAIL);
    }

    uint32_t idle = 0u, handled = 0u;
    int cancelled = 0;
    while (handled < REQ_MAX) {
        int64_t got = sys_ai_recv(rx, sizeof(rx));
        if (got == 0) {
            if (++idle >= IDLE_MAX) {
                print("[ai-svc] idle budget exhausted: the host stopped talking\n");
                break;
            }
            idle_gap();          /* pace the poll; see POLL_GAP_TSC above */
            continue;
        }
        if (got < 0) {
            print("[ai-svc] sys_ai_recv error ");
            print_i64(got);
            print("\n");
            break;
        }
        handled++;
        if (!handle_frame((uint32_t)got)) { cancelled = 1; break; }
    }
    if (handled >= REQ_MAX) {
        print("[ai-svc] retired after the per-session frame limit\n");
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
        sys_exit(VERDICT_OK);
    }
    print("[ai-svc] AI-SERVICE FAIL\n");
    sys_exit(VERDICT_FAIL);
    for (;;) { }
}
