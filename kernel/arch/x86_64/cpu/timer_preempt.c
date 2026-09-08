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
#include "smp.h"
#include "../../../drivers/serial.h"
#include "../../../proc/thread.h"
#include "../../../include/cpu_local.h"
#include <stddef.h>

static struct scheduler *g_sched = NULL;

void timer_preempt_init(struct scheduler *s)
{
    g_sched = s;
}

/*
 * v0.8 SMP exit criterion: ONE serial line per CPU for the entire boot, the
 * first time that CPU is standing on a thread the scheduler chose for it.
 *
 * This is the only honest evidence that a given core is SCHEDULING rather than
 * merely BOOTED. "[smp] AP online" proves the trampoline worked; this proves the
 * core took a timer interrupt, ran the picker against the shared ready queue,
 * and had its RSP moved onto the resulting thread's frame — i.e. it is doing
 * work. tests/integration/v0.8_smp_test.py requires one from every CPU.
 *
 * One-shot per CPU because the alternative is 1000 lines/second/core: the
 * serial port would become the scheduler's bottleneck and change the very
 * timing being measured. Indexed by cpu_index, which smp_init() guarantees is
 * dense and unique across all CPUs (including the BSP).
 */
static volatile uint8_t g_switch_logged[MAX_CPUS];

static void report_scheduling_live(struct cpu_local *cpu)
{
    if (cpu->current == NULL || cpu->cpu_index >= MAX_CPUS) {
        return;
    }
    if (g_switch_logged[cpu->cpu_index]) {
        return;
    }
    g_switch_logged[cpu->cpu_index] = 1;

    /* One atomic line: this fires from inside the timer ISR on every CPU, so
     * three separate serial_write() calls would let another core splice its own
     * output into the middle of this one. See serial.h. */
    uint64_t f = serial_line_begin();
    serial_line_str("[smp] cpu scheduling LIVE cpu_index=");
    serial_line_dec64(cpu->cpu_index);
    serial_line_str(" lapic_id=");
    serial_line_dec64(cpu->lapic_id);
    serial_line_str("\n");
    serial_line_end(f);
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
    struct cpu_local *cpu = get_cpu_local();
    struct thread *me = cpu->current;

    if (me != NULL) {
        me->preempt_rsp = current_rsp;

        /*
         * v0.8 Phase 7: the ONE place CPU time is measured. This tick was consumed
         * by `me`, whoever we end up switching to below — including the next == NULL
         * case, where `me` keeps running and the tick is still genuinely its own.
         * Unlocked on purpose: this CPU owns `me` for the whole window (on_cpu == 1
         * excludes every other CPU, see thread.h), so there is exactly one writer.
         */
        me->ticks++;

        if (me->state == THREAD_RUNNING) {
            me->state = THREAD_READY;
        }
    }

    /*
     * v0.8 SMP: pick WITHOUT publishing the outgoing thread. It stays
     * unreachable to the other CPUs (on_cpu is still 1, and it is not on the
     * queue) until sched_post_switch() below hands it over — by which point
     * this CPU is standing on the incoming thread's frame instead of its.
     */
    struct thread *next = scheduler_pick_next_preempt(s);

    if (next == NULL) {
        /* Nothing to switch to (pre-idle boot ticks, or already idle with an
         * empty queue): keep running whoever we interrupted, and undo the
         * RUNNING -> READY demotion so thread.h's "the queue holds only READY
         * threads, ->current is the RUNNING one" invariant still holds. */
        if (me != NULL) {
            me->state = THREAD_RUNNING;
            return me->preempt_rsp;
        }
        return current_rsp;
    }

    return next->preempt_rsp;
}

/*
 * v0.8 SMP: called from timer_isr.asm the instant RSP has moved to the
 * incoming thread's frame. See scheduler_finish_switch() — this is the
 * publish-the-outgoing-thread half of a switch, and it is in the ISR rather
 * than in decide_core precisely because "this CPU is off that stack" is a
 * fact only the assembly can establish.
 */
void sched_post_switch(void)
{
    struct cpu_local *cpu = get_cpu_local();
    struct thread *prev = cpu->prev;

    cpu->prev = NULL;
    if (g_sched == NULL) {
        return;
    }
    report_scheduling_live(cpu);
    if (prev == NULL) {
        return; /* first switch on this CPU — there was nothing to release */
    }
    scheduler_finish_switch(g_sched, prev);
}

uint64_t timer_preempt_decide(uint64_t current_rsp)
{
    /*
     * v0.8 SMP: every CPU arms its own LAPIC timer, so vector 32 now fires N
     * times per period. The monotonic kernel tick must advance once per
     * period, not once per CPU per period, or timer_get_ticks() (which
     * timestamps observation events) runs N x fast. One designated CPU owns
     * it; every CPU still acknowledges its OWN LAPIC below.
     */
    if (get_cpu_local()->is_bsp) {
        timer_tick();
    }
    extern void lapic_eoi(void);
    lapic_eoi();

    if (g_sched == NULL) {
        /* timer_preempt_init() was never called — should not happen if
         * kernel_main.c's call order is respected (init before STI),
         * but resuming whoever was interrupted, unchanged, is the safe
         * default rather than dereferencing a NULL scheduler. */
        return current_rsp;
    }

    uint64_t next_rsp = timer_preempt_decide_core(g_sched, current_rsp);
    struct thread *me = get_cpu_local()->current;
    if (me != NULL) {
        arch_thread_switch(me);
    }
    return next_rsp;
}
