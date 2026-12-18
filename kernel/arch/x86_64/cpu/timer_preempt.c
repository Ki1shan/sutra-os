/*
 * kernel/arch/x86_64/cpu/timer_preempt.c
 */

#include "timer_preempt.h"
#include "timer.h"
#include "pic.h"
#include "smp.h"
#include "../../../drivers/serial.h"
#include "../../../proc/thread.h"
#include "../../../include/cpu_local.h"
#include <stddef.h>

#ifdef HOST_TEST
__attribute__((weak)) int syscall_cancel_current_if_requested(void) { return 0; }
/* Interrupt-controller EOI pokes have no host meaning, and the scheduling-decision
 * tests (test_timer_preempt.c) don't exercise interrupt acknowledgement. Stub them
 * so the host link resolves — the real lapic.c/pic.c provide these in the kernel. */
__attribute__((weak)) void lapic_eoi(void) { }
__attribute__((weak)) void pic_send_eoi(int irq) { (void)irq; }
/* The xHCI HID poll runs off the BSP tick in the kernel; host tests never bring a
 * controller up, so stub it (the real one is in kernel/drivers/xhci.c). */
__attribute__((weak)) void xhci_poll(void) { }
__attribute__((weak)) void mouse_poll_absolute(void) { }
#else
extern int syscall_cancel_current_if_requested(void);
extern void xhci_poll(void);
extern void mouse_poll_absolute(void);
#endif

static struct scheduler *g_sched = NULL;

void timer_preempt_init(struct scheduler *s) { g_sched = s; }

static volatile uint8_t g_switch_logged[MAX_CPUS];

static void report_scheduling_live(struct cpu_local *cpu)
{
    if (cpu->current == NULL || cpu->cpu_index >= MAX_CPUS) return;
    if (g_switch_logged[cpu->cpu_index]) return;
    g_switch_logged[cpu->cpu_index] = 1;
    uint64_t f = serial_line_begin();
    serial_line_str("[smp] cpu scheduling LIVE cpu_index=");
    serial_line_dec64(cpu->cpu_index);
    serial_line_str(" lapic_id=");
    serial_line_dec64(cpu->lapic_id);
    serial_line_str("\n");
    serial_line_end(f);
}

/* Each timer event is attributed to the thread running on that CPU. The
 * aggregate counters make the reported busy ratio reflect all online CPUs. */
static uint64_t g_busy_ticks;
static uint64_t g_total_ticks;
void cpu_util_read(uint64_t *busy, uint64_t *total)
{
    *busy = __atomic_load_n(&g_busy_ticks, __ATOMIC_RELAXED);
    *total = __atomic_load_n(&g_total_ticks, __ATOMIC_RELAXED);
}

uint64_t timer_preempt_decide_core(struct scheduler *s, uint64_t current_rsp)
{
    struct cpu_local *cpu = get_cpu_local();
    struct thread *me = cpu->current;
    int cancelled = syscall_cancel_current_if_requested();

    if (me != NULL) {
        me->preempt_rsp = current_rsp;
        me->ticks++;
        __atomic_add_fetch(&g_total_ticks, 1u, __ATOMIC_RELAXED);
        if (me != cpu->idle)
            __atomic_add_fetch(&g_busy_ticks, 1u, __ATOMIC_RELAXED);
        if (!cancelled && me->state == THREAD_RUNNING) {
            me->state = THREAD_READY;
        }
    }

    struct thread *next = scheduler_pick_next_preempt(s);
    if (next == NULL) {
        if (me != NULL) {
            me->state = THREAD_RUNNING;
            return me->preempt_rsp;
        }
        return current_rsp;
    }
    return next->preempt_rsp;
}

void sched_post_switch(void)
{
    struct cpu_local *cpu = get_cpu_local();
    struct thread *prev = cpu->prev;
    cpu->prev = NULL;
    if (g_sched == NULL) return;
    report_scheduling_live(cpu);
    if (prev == NULL) return;
    scheduler_finish_switch(g_sched, prev);
}

uint64_t timer_preempt_decide(uint64_t current_rsp)
{
    timer_tick();
    if (get_cpu_local()->is_bsp) {
        xhci_poll();   /* drain USB HID reports at tick rate (no xHCI IRQ) */
        mouse_poll_absolute();
    }
    /* EOI both controllers. After SMP bring-up (ioapic_init + pic_disable) the
     * preemption source is the per-CPU LAPIC timer (vector 32), which MUST be
     * acknowledged via the LAPIC EOI register — without it the in-service bit
     * stays set and no further timer interrupts are ever delivered on that CPU,
     * so any thread parked in `sti;hlt` (sys_wait / ipc block) never resumes.
     * lapic_eoi() is a no-op when the LAPIC MMIO is unmapped (pure PIC boot),
     * and pic_send_eoi(0) is harmless against a disabled PIC — so this is
     * correct in PIC mode, APIC mode, and the transitional dual-source window. */
    extern void lapic_eoi(void);
    extern void pic_send_eoi(int);
    lapic_eoi();
    pic_send_eoi(0);

    if (g_sched == NULL) return current_rsp;

    uint64_t next_rsp = timer_preempt_decide_core(g_sched, current_rsp);
    struct thread *me = get_cpu_local()->current;
    if (me != NULL) {
        arch_thread_switch(me);
    }
    return next_rsp;
}
