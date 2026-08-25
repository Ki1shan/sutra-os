/*
 * tests/kernel/test_context_switch_host.c
 *
 * Real, executed proof that the context_switch mechanism works —
 * against context_switch_host_verify.S (the GNU-as twin), not the real
 * kernel's context_switch.asm directly, since this sandbox has no nasm
 * to assemble that file with. See that .S file's header for the full
 * reasoning on why a twin, and context_switch.asm's own header for why
 * it still needs a real QEMU/VirtualBox boot before being trusted.
 *
 * Deliberately self-contained: works directly with struct cpu_context
 * (context.h) and its own tiny stack-bootstrap helper — matching
 * thread_prepare_entry()'s exact logic, but reimplemented inline here
 * rather than linking kernel/proc/thread.c, to keep this file scoped to
 * proving the raw ABI mechanism alone, separate from proving
 * thread_prepare_entry() itself (already covered, purely in C, no
 * asm needed, in test_thread_pmm.c).
 *
 * Two "threads" (A and B) cooperatively ping-pong a fixed number of
 * times, each appending a character to a shared trace buffer, driven
 * by a shared switch counter so the total exchange count is
 * deterministic. Expected final trace: "ABABABM" — A and B alternate
 * three times each (6 switches total), then the 6th switch hands
 * control back to main, which appends 'M' and the program checks the
 * trace against that exact expected string.
 *
 * Build/run:
 *   gcc -Wall -Wextra -Ikernel/include -o /tmp/test_context_switch_host \
 *       tests/kernel/test_context_switch_host.c \
 *       tests/kernel/context_switch_host_verify.S
 *   /tmp/test_context_switch_host
 */

#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "../../kernel/arch/x86_64/cpu/context.h"

#define MAX_SWITCHES 6

static struct cpu_context ctx_main;
static struct cpu_context ctx_a;
static struct cpu_context ctx_b;

static uint8_t stack_a[65536]; /* generous size — this is a real, executing host stack frame, not a minimal kernel one */
static uint8_t stack_b[65536];

static char trace[64];
static int trace_len = 0;
static volatile int total_switches = 0;

static void trace_append(char c)
{
    trace[trace_len++] = c;
    trace[trace_len] = '\0';
}

/* Identical logic to kernel/proc/thread.c's thread_prepare_entry() —
 * see that function's comment for the full explanation of why rsp ends
 * up 8-mod-16, not 16-aligned, after this. */
static void prepare_entry(struct cpu_context *ctx, uint8_t *stack, uint64_t stack_size, void (*entry)(void))
{
    uint64_t top = (uint64_t)(uintptr_t)stack + stack_size;
    top &= ~(uint64_t)0xF; /* 16-byte align, matching thread_init()'s raw stack top */

    uint64_t *stack_top = (uint64_t *)(uintptr_t)top;
    stack_top -= 1;
    *stack_top = (uint64_t)(uintptr_t)entry;

    ctx->rbx = 0;
    ctx->rbp = 0;
    ctx->r12 = 0;
    ctx->r13 = 0;
    ctx->r14 = 0;
    ctx->r15 = 0;
    ctx->rsp = (uint64_t)(uintptr_t)stack_top;
}

static void body_a(void)
{
    for (;;) {
        trace_append('A');
        total_switches++;
        if (total_switches >= MAX_SWITCHES) {
            context_switch(&ctx_a, &ctx_main);
        } else {
            context_switch(&ctx_a, &ctx_b);
        }
    }
}

static void body_b(void)
{
    for (;;) {
        trace_append('B');
        total_switches++;
        if (total_switches >= MAX_SWITCHES) {
            context_switch(&ctx_b, &ctx_main);
        } else {
            context_switch(&ctx_b, &ctx_a);
        }
    }
}

int main(void)
{
    int tests_run = 0;
    int tests_failed = 0;

    printf("-- context_switch: deterministic cooperative interleaving, real execution --\n");

    prepare_entry(&ctx_a, stack_a, sizeof(stack_a), body_a);
    prepare_entry(&ctx_b, stack_b, sizeof(stack_b), body_b);

    /* ctx_main doesn't need bootstrapping — it's "wherever we already
     * are." context_switch's save half captures this call site's
     * real register state into it automatically, exactly like it would
     * for any other thread being switched away from. */
    context_switch(&ctx_main, &ctx_a);

    /* Execution resumes HERE only once the A/B ping-pong finishes and
     * switches back to ctx_main — proving the whole round trip, not
     * just a single one-way jump. */
    trace_append('M');

    printf("Observed trace: \"%s\"\n", trace);

    tests_run++;
    if (strcmp(trace, "ABABABM") == 0) {
        printf("PASS: trace exactly matches \"ABABABM\" — genuine deterministic interleaving across 6 real context switches plus the final return to main\n");
    } else {
        tests_failed++;
        printf("FAIL: expected \"ABABABM\", got \"%s\"\n", trace);
    }

    printf("\n=== %d/%d tests passed ===\n", tests_run - tests_failed, tests_run);
    return tests_failed == 0 ? 0 : 1;
}
