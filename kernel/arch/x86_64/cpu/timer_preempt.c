/*
 * kernel/arch/x86_64/cpu/timer_preempt.c
 *
 * See timer_preempt.h. The only place preemptive switching decisions
 * are made — timer_isr.asm has zero scheduling logic of its own, it
 * only performs the mechanical register save/restore around a call
 * into this file.
 */

#include "timer_preempt.h"
#include "timer.h"
#include "pic.h"
#include "../../../proc/thread.h"
#include <stddef.h>

static struct scheduler *g_sched = NULL;

void timer_preempt_init(struct scheduler *s)
{
    g_sched = s;
}

/*
 * Pure decision logic — no hardware side effects, no global state
 * (takes the scheduler explicitly). Separated from timer_preempt_decide()
 * below specifically so this can be host-tested directly: timer_tick()
 * and pic_send_eoi() both execute privileged port I/O instructions that
 * would misbehave (likely SIGSEGV) as a normal Linux process, exactly
 * the same "PMM addresses aren't real host memory" class of lesson
 * learned earlier in this project — see
 * tests/kernel/test_timer_preempt.c for the real, executed coverage
 * this split enables.
 */
uint64_t timer_preempt_decide_core(struct scheduler *s, uint64_t current_rsp)
{
    struct thread *me = s->current;

    if (me != NULL) {
        me->preempt_rsp = current_rsp;

        if (me->state == THREAD_RUNNING) {
            me->state = THREAD_READY;
        }
    }

    struct thread *next = scheduler_pick_next(s);

    if (next == NULL) {
        return (me != NULL) ? me->preempt_rsp : current_rsp;
    }

    return next->preempt_rsp;
}

uint64_t timer_preempt_decide(uint64_t current_rsp)
{
    timer_tick();
    pic_send_eoi(0); /* IRQ0 */

    if (g_sched == NULL) {
        /* timer_preempt_init() was never called — should not happen if
         * kernel_main.c's call order is respected (init before STI),
         * but resuming whoever was interrupted, unchanged, is the safe
         * default rather than dereferencing a NULL scheduler. */
        return current_rsp;
    }

    return timer_preempt_decide_core(g_sched, current_rsp);
}
