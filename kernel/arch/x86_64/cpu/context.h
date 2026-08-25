/*
 * kernel/arch/x86_64/cpu/context.h
 *
 * Minimal x86_64 CPU context for cooperative context switching.
 *
 * Deliberately holds ONLY the System V AMD64 callee-saved registers
 * (rbx, rbp, r12-r15) plus rsp — NOT a full register save (no rax/rcx/
 * rdx/rsi/rdi/r8-r11, no RIP field, no RFLAGS, no segment registers).
 * This is the classic minimal "swtch()" design: context_switch() is
 * itself an ordinary function, called via a normal `call` instruction.
 * The x86_64 System V ABI already guarantees the CALLER saves/restores
 * every caller-saved register around any `call` — context_switch() only
 * needs to preserve what the ABI says a *callee* must preserve, because
 * from the perspective of whoever calls it, it behaves like any other
 * function that happens to change which stack RSP points into. The
 * return address doesn't need an explicit field either: it's already on
 * the stack RSP points to, placed there by the `call` instruction that
 * invoked context_switch() in the first place — restoring the new
 * thread's saved RSP and executing `ret` naturally resumes it at
 * whatever address was on the top of that stack.
 *
 * NO FPU/SSE state — none exists to save. See ADR-0010: the whole
 * kernel is built with -mno-sse -mno-sse2 -mno-mmx -mno-80387, so no
 * compiler-generated code, including this context switch, ever touches
 * an XMM/MMX/x87 register. If a future milestone lifts that
 * restriction, this struct and the assembly that uses it MUST be
 * revisited together — adding FPU/SSE state to only one side would be
 * silently wrong.
 *
 * Field order matters: kernel/arch/x86_64/cpu/context_switch.asm (Stage
 * C) will address these fields by fixed byte offset, not by name. Any
 * change to this struct's layout requires a matching change there.
 */

#ifndef BUDDY_CONTEXT_H
#define BUDDY_CONTEXT_H

#include <stdint.h>

struct cpu_context {
    uint64_t rbx; /* offset 0  */
    uint64_t rbp; /* offset 8  */
    uint64_t r12; /* offset 16 */
    uint64_t r13; /* offset 24 */
    uint64_t r14; /* offset 32 */
    uint64_t r15; /* offset 40 */
    uint64_t rsp; /* offset 48 */
};

/*
 * Implemented in kernel/arch/x86_64/cpu/context_switch.asm — the real
 * kernel deliverable — OR in tests/kernel/context_switch_host_verify.S
 * — the host-side verification twin, same symbol name, never linked
 * into the same binary as the real kernel. Declared once, here, so any
 * C code that calls it (e.g. a scheduler/yield glue function) compiles
 * identically and is genuinely host-testable against the twin, not
 * just conceptually mirrored by it. See both .asm/.S files' header
 * comments for the full reasoning.
 */
void context_switch(struct cpu_context *old, struct cpu_context *new_ctx);

#endif /* BUDDY_CONTEXT_H */
