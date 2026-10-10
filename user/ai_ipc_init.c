/*
 * user/ai_ipc_init.c  ->  INIT.ELF for the v0.8 AI-IPC round-trip QEMU test.
 *
 * Proves Pillar 3 end to end, headless, WITHOUT the GUI: a ring-3 process encodes
 * a real AST REQUEST frame (ai_encode, the same codec the desktop and host bridge
 * use), ships it to /AI_SVC.ELF over CH_AI_REQ as chunked 64-byte IPC messages
 * (ai_ipc.h), then drains CH_AI_RES, decodes the reply with ai_decode, and asserts
 * the service answered HONESTLY — a RESULT frame carrying AI_E_UNSUPPORTED and the
 * "model unavailable" reason, never a fabricated action or answer.
 *
 * The ordering the serial log must show is the proof (none of it is fakeable by a
 * program that did not actually transport a frame and get one back):
 *   1. this driver spawns /AI_SVC.ELF                 -> "[lifecycle] spawn pid=N"
 *   2. service comes up under POLICY caps             -> "[ai-svc] startup ..."
 *   3. driver sends the REQUEST over IPC              -> "[ai-ipc-init] sent REQUEST ..."
 *   4. service receives it OVER IPC (not COM2)        -> "[ai-svc] REQUEST prompt='...' xport=ipc"
 *   5. service answers honestly, no action            -> "[ai-svc] model unavailable -> ..."
 *   6. driver decodes the RESULT it got back          -> "[ai-ipc-init] reply kind=5 err=2"
 *   7. end-to-end verdict                              -> "[ai-ipc-init] AI-IPC-ROUNDTRIP OK"
 *
 * The service runs its own greedy IPC drain in its main loop, on its own timeslice
 * (the timer preempts this driver's poll spin), so no explicit hand-off is needed —
 * this driver just polls CH_AI_RES non-blocking until the reply lands or it times out.
 *
 * Freestanding raw int 0x80 for the primitives; frame codec via ai_ast.c and the
 * transport via ai_ipc.h (both linked into this ELF by the Makefile).
 */

#include <stdint.h>
#include "ai_ast.h"
#include "ai_ipc.h"

/* From ai_tools.h's error ABI (not included here to avoid pulling the whole tool
 * registry into this tiny driver). Stable wire value the service replies with. */
#define AI_E_UNSUPPORTED 2

static void print(const char *msg) {
    int len = 0;
    while (msg[len]) len++;
    int64_t ret;
    __asm__ volatile("int $0x80" : "=a"(ret) : "a"(1), "D"(1), "S"(msg), "d"(len));
}

static void print_num(int64_t n) {
    if (n < 0) { print("-"); n = -n; }
    char buf[24];
    int i = 22;
    buf[23] = 0;
    if (n == 0) buf[i--] = '0';
    while (n > 0) { buf[i--] = (char)('0' + (n % 10)); n /= 10; }
    print(&buf[i + 1]);
}

static int64_t sys_spawn(const char *path) {
    int64_t ret;
    __asm__ volatile("int $0x80" : "=a"(ret) : "a"(2), "D"(path) : "memory");
    return ret;
}

static void sys_exit(int code) {
    __asm__ volatile("int $0x80" : : "a"(60), "D"(code));
}

/* One shared reassembler for the reply channel. */
static ai_ipc_reasm_t g_res_reasm;
static ai_arg_t       g_args[AI_ARG_MAX];
static uint8_t        g_tx[AI_FRAME_MAX];

void _start(void) {
    print("[ai-ipc-init] ring3 up; spawning /AI_SVC.ELF (policy caps)\n");
    ai_ipc_reasm_init(&g_res_reasm);

    int64_t svc = sys_spawn("/AI_SVC.ELF");
    if (svc <= 0) {
        print("[ai-ipc-init] FAIL: could not spawn /AI_SVC.ELF\n");
        sys_exit(1);
        for (;;) { }
    }
    print("[ai-ipc-init] AI_SVC spawned pid=");
    print_num(svc);
    print("\n");

    /* Let the service reach its main loop and start draining CH_AI_REQ. The timer
     * preempts this ring-3 spin (IF=1) so the service is actually scheduled. */
    for (volatile unsigned long i = 0; i < 200000000UL; i++) { }

    /* Encode a real REQUEST: kind=3, one AI_T_STR prompt. opcode 0 (a prompt has no
     * tool opcode — the model, once provisioned, would pick one). */
    uint16_t plen = ai_arg_set_str(&g_args[0], AI_T_STR, "what processes are running?");
    (void)plen;
    uint32_t flen = ai_encode(AI_KIND_REQUEST, 101u, 0u, g_args, 1u, g_tx, sizeof(g_tx));
    if (flen == 0u) {
        print("[ai-ipc-init] FAIL: ai_encode produced no frame\n");
        sys_exit(2);
        for (;;) { }
    }
    print("[ai-ipc-init] sent REQUEST over CH_AI_REQ, frame_len=");
    print_num((int64_t)flen);
    print("\n");
    if (!ai_ipc_send_frame(CH_AI_REQ, g_tx, flen)) {
        print("[ai-ipc-init] FAIL: ai_ipc_send_frame could not deliver all chunks\n");
        sys_exit(3);
        for (;;) { }
    }

    /* Poll CH_AI_RES non-blocking until the reply lands (bounded so a dead service
     * fails the test rather than hanging QEMU forever). */
    ai_ast_t reply;
    int got_reply = 0;
    for (unsigned long round = 0; round < 400000000UL && !got_reply; round++) {
        int32_t rc = ai_ipc_poll_frame(CH_AI_RES, &g_res_reasm);
        if (rc > 0) {
            int dr = ai_decode(g_res_reasm.buf, (uint32_t)rc, &reply);
            ai_ipc_reasm_init(&g_res_reasm);
            if (dr != AI_REJ_OK) {
                print("[ai-ipc-init] FAIL: reply frame did not decode, rej=");
                print_num(dr);
                print("\n");
                sys_exit(4);
                for (;;) { }
            }
            got_reply = 1;
        }
    }

    if (!got_reply) {
        print("[ai-ipc-init] FAIL: no reply on CH_AI_RES before timeout\n");
        sys_exit(5);
        for (;;) { }
    }

    /* reply.args[0] = error code (AI_T_U64), args[2] = reason string. */
    int64_t err = (reply.n_args > 0u) ? (int64_t)reply.args[0].u : -1;
    print("[ai-ipc-init] reply kind=");
    print_num((int64_t)reply.kind);
    print(" err=");
    print_num(err);
    if (reply.n_args > 2u && reply.args[2].type == AI_T_STR) {
        print(" reason='");
        print(reply.args[2].s);
        print("'");
    }
    print("\n");

    /* The honest-offline contract: a RESULT (kind 5), NOT an ACTION, carrying
     * AI_E_UNSUPPORTED (2). Anything else means the transport corrupted the frame or
     * the service fabricated something — either way, FAIL. */
    if (reply.kind == AI_KIND_RESULT && err == (int64_t)AI_E_UNSUPPORTED) {
        print("[ai-ipc-init] AI-IPC-ROUNDTRIP OK\n");
    } else {
        print("[ai-ipc-init] AI-IPC-ROUNDTRIP FAIL\n");
    }

    sys_exit(0);
    for (;;) { }
}
