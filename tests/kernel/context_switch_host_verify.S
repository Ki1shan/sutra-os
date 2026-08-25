# tests/kernel/context_switch_host_verify.S
#
# HOST VERIFICATION TWIN of kernel/arch/x86_64/cpu/context_switch.asm —
# this is NOT the kernel deliverable and is never linked into the real
# kernel build (it doesn't appear in the Makefile's kernel C_SOURCES/
# ASM_SOURCES at all). Identical register-save/restore logic,
# hand-translated from NASM/Intel syntax to GNU-as/AT&T syntax, so it
# can actually be assembled and RUN on this host — nasm doesn't exist
# in this environment (see docs/development/development-environment.md),
# but GNU `as`/`gcc` do.
#
# Its only purpose: prove, via real execution — not visual inspection,
# not "it assembles so it's probably right" — that the underlying
# x86_64 ABI mechanism genuinely works: callee-saved register save/
# restore across a switch, stack-pointer swap between two independent
# execution contexts, and the "first entry via a manufactured return
# address" bootstrap technique thread_prepare_entry() relies on. See
# test_context_switch_host.c for what it actually demonstrates.
#
# Field offsets (0, 8, 16, 24, 32, 40, 48) match
# kernel/arch/x86_64/cpu/context.h exactly, same as the real NASM file.
# If one changes, both must, and the logic here and there is kept
# manually in sync — there is no automatic mechanism enforcing that,
# same limitation as any hand-written assembly in this project.
#
# void context_switch(struct cpu_context *old, struct cpu_context *new);
# System V AMD64: rdi = old, rsi = new — SAME symbol name as the real
# kernel function, deliberately. Host test binaries and the real kernel
# binary are never linked together (this sandbox can't even build the
# real kernel — no cross-toolchain), so there is no actual collision
# risk, and using the same name means C code written against
# kernel/arch/x86_64/cpu/context.h's declaration (e.g. a future
# scheduler/yield glue function) can be host-tested against THIS file
# exactly as written, not a hand-mirrored approximation of it.

    .text
    .globl context_switch
    .type context_switch, @function

context_switch:
    movq %rbx, 0(%rdi)
    movq %rbp, 8(%rdi)
    movq %r12, 16(%rdi)
    movq %r13, 24(%rdi)
    movq %r14, 32(%rdi)
    movq %r15, 40(%rdi)
    movq %rsp, 48(%rdi)

    movq 0(%rsi), %rbx
    movq 8(%rsi), %rbp
    movq 16(%rsi), %r12
    movq 24(%rsi), %r13
    movq 32(%rsi), %r14
    movq 40(%rsi), %r15
    movq 48(%rsi), %rsp

    ret

    .size context_switch, . - context_switch

/* Marks this object as not requiring an executable stack — standard
 * GNU-as hygiene for hand-written .S files; without it, the linker
 * conservatively assumes the opposite and warns. Host-verification-only
 * concern: the real kernel's NASM-assembled objects don't have this
 * warning class at all. */
    .section .note.GNU-stack,"",@progbits
