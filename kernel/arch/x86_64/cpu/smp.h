#pragma once
#include <stdint.h>

#define MAX_CPUS 256

struct cpu_local; /* forward-declared — see kernel/include/cpu_local.h */

struct cpu_info {
    uint32_t apic_id;
    uint32_t acpi_processor_id;
    int is_bsp;
    int is_online;

    /* v0.8 SMP: this CPU's per-CPU area (gs:0 on that CPU). Allocated and
     * zeroed by smp_init() BEFORE the AP is released, so the AP's very first
     * C instruction already has a valid get_cpu_local(). NULL means bring-up
     * was not attempted or its allocation failed — smp_start_scheduling()
     * skips such an entry rather than writing through NULL. */
    struct cpu_local *local;
};

extern struct cpu_info g_cpus[MAX_CPUS];
extern int g_cpu_count;
extern uint32_t g_bsp_apic_id;

/* Number of APs that have reached the end of their bring-up sequence. */
extern volatile int g_aps_started;

/*
 * v0.8 SMP: the release gate. 0 while the BSP is still single-threadedly
 * building kernel state that has no lock discipline for a second scheduler
 * (the selftests, INIT's spawn, the per-CPU idle threads); 1 once every CPU
 * may arm its own LAPIC timer and start pulling threads off the shared ready
 * queue. Each AP spins on this and NOTHING before it touches the scheduler.
 */
extern volatile int g_smp_sched_live;

void smp_init(void);
void smp_register_cpu(uint32_t apic_id, uint32_t acpi_processor_id);

/*
 * v0.8 SMP: give every CPU (BSP included) its own private idle thread, then
 * open the gate above. Call ONCE, from the BSP, immediately before the BSP's
 * own `sti` — after the ready queue has its first real thread on it and after
 * every interrupts-masked boot selftest has finished.
 *
 * The idle threads are created here, on one CPU, on purpose: thread_create()
 * touches the PMM and process_add_thread() head-inserts into a shared list,
 * and doing that from N CPUs concurrently would need a lock for a one-time
 * boot step that is trivially serial instead.
 */
void smp_start_scheduling(void);
