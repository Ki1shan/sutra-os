/*
 * kernel/arch/x86_64/cpu/timer_preempt.h
 *
 * v0.3 Stage F: the C-side decision logic timer_isr.asm calls into.
 * Bridges the timer interrupt to the existing, unchanged scheduler
 * (kernel/proc/scheduler.h) — reuses scheduler_pick_next() as-is (pure
 * ready-queue bookkeeping, no coupling to either switch mechanism, see
 * that function's own header comment) rather than duplicating
 * scheduling logic for the preemptive path.
 */

#ifndef BUDDY_TIMER_PREEMPT_H
#define BUDDY_TIMER_PREEMPT_H

#include "../../../proc/scheduler.h"
#include <stdint.h>

/* Must be called once, before STI, with the scheduler instance the
 * preemptive path should drive. Threads must already be enqueued
 * (scheduler_enqueue()) before the first timer tick can pick one. */
void timer_preempt_init(struct scheduler *s);

/*
 * Pure decision logic, no hardware side effects — see timer_preempt.c's
 * comment on why this is split out. Host-tested directly in
 * tests/kernel/test_timer_preempt.c. timer_preempt_decide() (below)
 * wraps this with the real timer_tick()/pic_send_eoi() side effects for
 * the actual ISR call path.
 */
uint64_t timer_preempt_decide_core(struct scheduler *s, uint64_t current_rsp);

/* Called ONLY from timer_isr.asm — not a general-purpose API. Takes the
 * currently-interrupted thread's full-frame rsp, returns the rsp to
 * actually resume with (same one, if no switch; a different thread's
 * preempt_rsp, if the scheduler picked someone else). See
 * timer_isr.asm's header comment for the full mechanism this
 * participates in. */
uint64_t timer_preempt_decide(uint64_t current_rsp);

/*
 * v0.8 SMP: called ONLY from timer_isr.asm, immediately after `mov rsp, rax`
 * has moved this CPU onto the incoming thread's frame and before the register
 * pops. Publishes the outgoing thread (get_cpu_local()->prev) back to the
 * shared ready queue via scheduler_finish_switch().
 *
 * It cannot live inside timer_preempt_decide(): at that point this CPU is
 * still executing on the outgoing thread's kernel stack, and a second CPU
 * that picked the thread up would iretq onto that same stack. The whole
 * reason this is a separate function is that only the assembly knows when RSP
 * has actually moved.
 */
void sched_post_switch(void);

#endif /* BUDDY_TIMER_PREEMPT_H */
