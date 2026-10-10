/*
 * user/ai_chat_probe.c  ->  INIT.ELF for the model-PRESENT chat stress test.
 *
 * Unlike ai_ipc_init.c (model-absent, asserts MODEL_UNAVAILABLE), this driver is
 * booted against a disk that carries the real SUTRA model + tokenizer. It spawns
 * /AI_SVC.ELF, sends real free-text prompts over CH_AI_REQ, and reassembles the
 * STREAMED reply: the service answers as a sequence of RESULT frames, each with
 *   args[0]=err  args[1]=1(more)/0(final)  args[2]=text chunk.
 * The driver appends args[2] until args[1]==0, then prints the whole answer to
 * serial so we can read exactly what the model said. This is the real "does it
 * talk in the OS" test — every prompt goes through the AST REQUEST path, the
 * on-guest tokenizer, the 28-layer transformer, and back through detokenize.
 *
 * Nothing here fakes an answer: whatever the model emits is what prints.
 */

#include <stdint.h>
#include "ai_ast.h"
#include "ai_ipc.h"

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
static void sys_yield(void) {
    __asm__ volatile("int $0x80" : : "a"(16) : "memory");  /* SYS_YIELD=16 (0 aliases -ENOSYS) */
}

static ai_ipc_reasm_t g_res_reasm;
static ai_arg_t       g_args[AI_ARG_MAX];
static uint8_t        g_tx[AI_FRAME_MAX];
static char           g_reply[8192];

/* Send one prompt, reassemble the streamed reply, print it. Returns 1 on a clean
 * final frame, 0 on timeout/decode error. */
static int ask(const char *prompt, uint32_t seq) {
    print("\n[chat] >>> ");
    print(prompt);
    print("\n");

    uint16_t plen = ai_arg_set_str(&g_args[0], AI_T_STR, prompt);
    (void)plen;
    uint32_t flen = ai_encode(AI_KIND_REQUEST, seq, 0u, g_args, 1u, g_tx, sizeof(g_tx));
    if (flen == 0u) { print("[chat] encode failed\n"); return 0; }
    if (!ai_ipc_send_frame(CH_AI_REQ, g_tx, flen)) {
        print("[chat] send failed\n"); return 0;
    }

    uint32_t rlen = 0u;
    int done = 0;
    int last_err = -1;
    /* Generous bound: full inference is many per-token vocabulary scans. The VM
     * is powered off externally if a reply never completes. */
    for (unsigned long round = 0; round < 4000000000UL && !done; round++) {
        int32_t rc = ai_ipc_poll_frame(CH_AI_RES, &g_res_reasm);
        if (rc <= 0) { sys_yield(); continue; }
        ai_ast_t reply;
        int dr = ai_decode(g_res_reasm.buf, (uint32_t)rc, &reply);
        ai_ipc_reasm_init(&g_res_reasm);
        if (dr != AI_REJ_OK) { print("[chat] reply decode failed\n"); return 0; }
        last_err = (reply.n_args > 0u) ? (int)reply.args[0].u : -1;
        int more = (reply.n_args > 1u) ? (int)reply.args[1].u : 0;
        if (reply.n_args > 2u && reply.args[2].type == AI_T_STR) {
            const char *s = reply.args[2].s;
            for (uint32_t i = 0u; s[i] && rlen < sizeof(g_reply) - 1u; i++)
                g_reply[rlen++] = s[i];
        }
        if (!more) done = 1;
    }
    g_reply[rlen] = 0;
    if (!done) { print("[chat] <<< (timeout, partial) "); }
    else       { print("[chat] <<< "); }
    print(g_reply);
    print("\n[chat] reply_bytes="); print_num((int64_t)rlen);
    print(" err="); print_num((int64_t)last_err); print("\n");
    return done;
}

void _start(void) {
    print("[chat] ring3 up; spawning /AI_SVC.ELF (policy caps)\n");
    ai_ipc_reasm_init(&g_res_reasm);
    int64_t svc = sys_spawn("/AI_SVC.ELF");
    if (svc <= 0) { print("[chat] FAIL: spawn /AI_SVC.ELF\n"); sys_exit(1); for(;;){} }
    print("[chat] AI_SVC pid="); print_num(svc); print("\n");

    /* Let the service reach its resident loop (probe model, load tokenizer). */
    for (volatile unsigned long i = 0; i < 200000000UL; i++) { }

    ask("Who are you?", 201u);
    ask("What is 2+2?", 202u);
    ask("What operating system are you running on?", 203u);
    ask("Write a C function that adds two integers.", 204u);

    print("\n[chat] CHAT-STRESS-DONE\n");
    sys_exit(0);
    for (;;) { }
}
