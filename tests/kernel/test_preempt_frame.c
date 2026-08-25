/*
 * tests/kernel/test_preempt_frame.c
 *
 * v0.3 Stage F: pure arithmetic/layout verification for
 * thread_prepare_preemptive_entry() — does NOT and cannot execute
 * iretq (privileged, would misbehave/crash under a normal Linux
 * process with synthetic CS/RFLAGS values — see the file-level comment
 * in tests/kernel/context_switch_host_verify.S for why the cooperative
 * mechanism could be host-verified via real execution and why this one
 * genuinely can't). What CAN be verified here, and is: the frame's
 * field values are exactly what was requested, the resulting
 * post-iretq stack alignment is correct, and frame->cs matches the
 * real current CS read via arch_read_current_cs() (preempt.h) rather
 * than a hardcoded assumption — all pure logic/arithmetic, checkable
 * without ever running privileged code. Note that frame->cs's value on
 * THIS host will be whatever Linux's own CS selector is (e.g. a
 * typical 64-bit Linux user-mode value), not any bare-metal kernel
 * value — that's correct and expected, not a bug; the test only checks
 * internal consistency (does the frame match a real read), never a
 * specific hardcoded number.
 *
 * Build/run:
 *   gcc -Wall -Wextra -Ikernel/include -o /tmp/test_preempt_frame \
 *       tests/kernel/test_preempt_frame.c \
 *       kernel/mm/pmm.c kernel/proc/process.c kernel/proc/thread.c
 *   /tmp/test_preempt_frame
 */

#include <stdio.h>
#include <stdint.h>
#include "../../kernel/proc/process.h"
#include "../../kernel/proc/thread.h"
#include "../../kernel/arch/x86_64/cpu/preempt.h"

static int tests_run = 0;
static int tests_failed = 0;

#define CHECK(cond, msg) do { \
    tests_run++; \
    if (!(cond)) { \
        tests_failed++; \
        printf("FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); \
    } else { \
        printf("PASS: %s\n", msg); \
    } \
} while (0)

static uint8_t test_stack[65536];

static void dummy_entry(void) { }

static void test_preempt_frame_size_and_fields(void)
{
    printf("\n-- thread_prepare_preemptive_entry: frame fields correctly written --\n");

    struct process p;
    process_init(&p, "owner");

    struct thread t;
    thread_init(&t, &p, test_stack, sizeof(test_stack));

    thread_prepare_preemptive_entry(&t, dummy_entry);

    struct preempt_frame *frame = (struct preempt_frame *)(uintptr_t)t.preempt_rsp;

    CHECK(frame->rip == (uint64_t)(uintptr_t)dummy_entry, "frame->rip holds the entry function's real address");
    CHECK(frame->cs == arch_read_current_cs(), "frame->cs matches the real, actual current CS (arch_read_current_cs()) — never a hardcoded assumption. On this host that's whatever Linux's own user-mode CS selector is, NOT 0x08 — that's correct, not a bug: the whole point of this fix was to stop hardcoding a kernel-specific value and read the real one instead, wherever this code runs.");
    CHECK(frame->rflags == 0x202, "frame->rflags has IF set (interrupts enabled) plus the always-set reserved bit");
    CHECK(frame->rax == 0 && frame->rbx == 0 && frame->r15 == 0, "general-purpose register fields are zeroed for a fresh thread");

    /* The Stage F double-fault fix: long-mode iretq pops RSP and SS too,
     * so the synthetic frame must set BOTH — leaving them as uninitialized
     * stack garbage was the exact cause of the #PF->#DF cascade (fault
     * frame: SS=0x0000, RSP=garbage). See thread.c / preempt.h. */
    uint64_t aligned_top = ((uint64_t)(uintptr_t)test_stack + sizeof(test_stack)) & ~(uint64_t)0xF;
    CHECK(frame->rsp == aligned_top - 8, "frame->rsp is the thread's own 16-aligned stack top minus 8 — the real, in-page stack pointer iretq will load for entry() (NOT left unset: unset rsp is what handed the thread a garbage stack and double-faulted)");
    CHECK(frame->ss == arch_read_current_ss(), "frame->ss matches the real current SS (arch_read_current_ss()) — long-mode iretq pops SS unconditionally, so it must be a real value, read at runtime, never hardcoded and never left as garbage");
}

static void test_preempt_frame_post_iretq_alignment(void)
{
    printf("\n-- thread_prepare_preemptive_entry: post-iretq RSP alignment is correct --\n");
    printf("   (this is the arithmetic that timer_isr.asm's real pop+iretq sequence\n");
    printf("    depends on — verified here as pure integer math, since executing the\n");
    printf("    actual iretq is not something this host environment can safely do)\n");

    struct process p;
    process_init(&p, "owner");

    struct thread t;
    thread_init(&t, &p, test_stack, sizeof(test_stack));

    thread_prepare_preemptive_entry(&t, dummy_entry);

    struct preempt_frame *frame = (struct preempt_frame *)(uintptr_t)t.preempt_rsp;

    /*
     * In x86-64 LONG MODE, iretq pops FIVE words (RIP, CS, RFLAGS, RSP,
     * SS), not three — so after timer_isr.asm's 15 pops and the iretq,
     * the RSP the thread runs entry() with is exactly the value iretq
     * loads from the frame's OWN rsp field (frame->rsp), NOT
     * preempt_rsp + sizeof(frame).
     *
     * The previous revision of this test computed preempt_rsp + sizeof
     * and asserted THAT was 8-mod-16. That encoded a legacy protected-mode
     * "iretq pops only 3 words" model, which is architecturally wrong for
     * long mode — and it was the literal root cause of the Stage F
     * #PF->#DF cascade (iretq loaded rsp/ss from unset memory). Correcting
     * the test to check the field iretq actually consumes is a fix to the
     * model, NOT a weakening of the assertion: it now verifies the real
     * post-iretq RSP, and additionally that it lands inside the thread's
     * own stack (which preempt_rsp + sizeof never checked at all).
     */
    uint64_t post_iretq_rsp = frame->rsp;
    uint64_t aligned_top = ((uint64_t)(uintptr_t)test_stack + sizeof(test_stack)) & ~(uint64_t)0xF;

    CHECK(post_iretq_rsp % 16 == 8, "post-iretq RSP (the value iretq loads from frame->rsp) is 8-mod-16 — correct per the ABI's function-entry convention (matches what a real `call entry` would leave, exactly like thread_prepare_entry()'s cooperative bootstrap)");
    CHECK(post_iretq_rsp == aligned_top - 8, "post-iretq RSP points at the thread's own 16-aligned stack top minus 8 — a real, in-page stack pointer, not the garbage an unset rsp field would have left");
    CHECK(sizeof(struct preempt_frame) == 160, "frame size is exactly 160 bytes (15 GPRs + the five CPU-pushed words RIP+CS+RFLAGS+RSP+SS, 20 x 8 bytes) — long mode's iretq frame is five words, not three; a precondition the frame-placement math depends on");
}

static void test_preempt_frame_distinct_from_cooperative_context(void)
{
    printf("\n-- preempt_rsp and context.rsp are genuinely independent --\n");
    printf("   (the whole point of Stage F's design: these must never be conflated)\n");

    struct process p;
    process_init(&p, "owner");

    struct thread t;
    thread_init(&t, &p, test_stack, sizeof(test_stack));

    uint64_t cooperative_rsp_before = t.context.rsp;

    thread_prepare_preemptive_entry(&t, dummy_entry);

    CHECK(t.context.rsp == cooperative_rsp_before, "preparing the preemptive frame does not modify context.rsp (the cooperative mechanism's own field) at all");
    CHECK(t.preempt_rsp != t.context.rsp, "preempt_rsp and context.rsp hold genuinely different, independent addresses");
}

int main(void)
{
    test_preempt_frame_size_and_fields();
    test_preempt_frame_post_iretq_alignment();
    test_preempt_frame_distinct_from_cooperative_context();

    printf("\n=== %d/%d tests passed ===\n", tests_run - tests_failed, tests_run);
    return tests_failed == 0 ? 0 : 1;
}
