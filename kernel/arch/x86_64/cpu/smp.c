/*
 * kernel/arch/x86_64/cpu/smp.c — v0.8: real multi-CPU bring-up AND scheduling.
 *
 * Phase 4 brought every AP fully into long mode and then parked it at `cli; hlt`
 * forever, because the kernel state an AP would have touched (the scheduler, the
 * process table, the VFS, the IPC channels, the TSS, the "active address space")
 * was uniprocessor-safe only. That was an honest invariant, not real SMP: N-1
 * cores did no work.
 *
 * Every one of those single-CPU assumptions has now been replaced with a real
 * one (per-CPU cpu_local/TSS/CR3 tracking, on_cpu/on_rq thread ownership, and a
 * lock over each piece of shared state), so this file's job changes from
 * "prove the trampoline works, then park" to "bring the AP all the way up to a
 * scheduling CPU". An AP now arms its OWN LAPIC timer, enters
 * timer_preempt_decide() on every tick like the BSP does, and pulls real threads
 * off the one shared ready queue.
 *
 * Bring-up order inside ap_main() is not arbitrary — see the comments there;
 * each step is a precondition of the next, and getting them out of order gives a
 * triple fault rather than a warning.
 */

#include "smp.h"
#include "lapic.h"
#include "../../../drivers/serial.h"
#include "../../../drivers/keyboard.h"
#include "../../../mm/pmm.h"
#include "../include/cpu_local.h"
#include "../../../proc/thread.h"
#include "../../../proc/process.h"
#include "../../../proc/scheduler.h"
#include "msr.h"

extern char smp_trampoline_start[];
extern char smp_trampoline_end[];
extern uint64_t smp_trampoline_data_cr3;
extern uint64_t smp_trampoline_data_stack;
extern uint64_t smp_trampoline_data_entry;
extern uint64_t smp_trampoline_data_gs;

struct cpu_info g_cpus[MAX_CPUS];
int g_cpu_count = 0;
volatile int g_aps_started = 0;
volatile int g_smp_sched_live = 0;
uint32_t g_bsp_apic_id = 0;

extern void ap_main(struct cpu_local *local);
extern struct scheduler preempt_sched;

/*
 * Trampoline handoff acknowledgement.
 *
 * There is ONE trampoline data block (stack / entry / gs / cr3) at HHDM+0x8000,
 * and the loop below rewrites it for each AP in turn. Releasing AP n+1 before
 * AP n has consumed those words hands both APs the SAME initial RSP — two CPUs
 * pushing to one 4 KiB stack, which is memory corruption during boot with no
 * symptom until much later. The old code only slept ~10k PAUSEs between SIPIs
 * and hoped; that was tolerable when an AP's whole life was `cli; hlt` and is
 * not now.
 *
 * Each AP stores 1 here as its first C statement — by which point the
 * trampoline has already loaded RSP and RDI, so the block is free to reuse.
 */
static volatile int g_tramp_ack = 0;

static void delay(int count) {
    for (volatile int i = 0; i < count; i++) {
        __asm__ volatile("pause");
    }
}

/* Zero a freshly-PMM-allocated page. Byte-wise through a volatile pointer: a
 * plain loop here is lowered to memset at -O2, and this kernel links no libc
 * (the built image is checked to carry no memset/memcpy reference). */
static void zero_page(void *p)
{
    volatile uint8_t *b = (volatile uint8_t *)p;
    for (uint64_t i = 0; i < 4096; i++) {
        b[i] = 0;
    }
}

/*
 * Every multi-part log line in this file goes through the serial.h atomic-line
 * bracket rather than a run of serial_write() calls. Bring-up is the one phase
 * where N CPUs log concurrently by construction (the APs come up in parallel
 * with each other and with the BSP's loop, and the scheduling gate releases all
 * of them at once), and a spliced line here is either an unparseable marker for
 * the integration test or an unreadable diagnostic in the exact failure case it
 * exists to explain.
 */
static void log_id_line(const char *prefix, uint64_t value)
{
    uint64_t f = serial_line_begin();
    serial_line_str(prefix);
    serial_line_dec64(value);
    serial_line_str("\n");
    serial_line_end(f);
}

void smp_init(void)
{
    g_bsp_apic_id = lapic_read(0x020) >> 24;
    log_id_line("[smp] BSP APIC ID: ", g_bsp_apic_id);

    uint64_t hhdm = pmm_hhdm_offset();
    void *trampoline_dest = (void *)(hhdm + 0x8000);
    uint64_t trampoline_size = (uint64_t)smp_trampoline_end - (uint64_t)smp_trampoline_start;

    for(uint64_t _i=0; _i<trampoline_size; _i++) { ((volatile uint8_t*)trampoline_dest)[_i] = ((volatile uint8_t*)smp_trampoline_start)[_i]; }

    uint64_t current_cr3;
    __asm__ volatile ("mov %%cr3, %0" : "=r"(current_cr3));

    // Temporarily identity-map the first 512GB so the APs can enable paging.
    // HHDM is at PML4 index 256. We copy it to PML4 index 0.
    volatile uint64_t *pml4 = (volatile uint64_t *)(hhdm + (current_cr3 & ~0xFFF));
    pml4[0] = pml4[256];

    __asm__ volatile ("mov %%cr3, %0" : "=r"(current_cr3));

    for (int i = 0; i < g_cpu_count; i++) {
        if (g_cpus[i].apic_id == g_bsp_apic_id) {
            /* The BSP is already running: it needs no trampoline, only the
             * cpu_local kernel_main built for it on the stack. */
            g_cpus[i].is_bsp = 1;
            g_cpus[i].is_online = 1;
            g_cpus[i].local = get_cpu_local();
            /* cpu_index must be this CPU's slot in g_cpus[], not a guess.
             * kernel_main sets it to 0 before ACPI has been parsed, but ACPI is
             * free to report the BSP at any index — if it lands at, say, 2 then
             * the AP at index 0 would also believe it is cpu_index 0, and every
             * per-CPU-indexed array in the kernel would alias two CPUs onto one
             * slot. Overwrite it here, where the real index is known. */
            g_cpus[i].local->cpu_index = (uint32_t)i;
            /* And its REAL LAPIC id. kernel_main initialises this to 0 with a
             * "will be updated in lapic_init()" note that was never true —
             * lapic_init() does not touch cpu_local. 0 happens to be correct on
             * QEMU, which is exactly why an unset value must not be left to look
             * like a reported one. g_bsp_apic_id above is hardware-read. */
            g_cpus[i].local->lapic_id = g_bsp_apic_id;
            log_id_line("[smp] cpu is BSP, already online: apic_id=", g_cpus[i].apic_id);
            continue;
        }

        /*
         * Per-CPU area FIRST, and ZEROED, and with self already published.
         * get_cpu_local() reads gs:0, i.e. local->self, and the trampoline sets
         * GS_BASE from this pointer — so if `self` were still PMM garbage when
         * the AP entered C, its first get_cpu_local() would return a wild
         * pointer and the next store through it would corrupt arbitrary memory.
         * Every other field must be 0 for the same class of reason: `idle`,
         * `prev`, `current`, `tss_rsp0` and `active_*` are all tested against
         * NULL / compared as state, never merely assigned.
         */
        uint64_t phys = (uint64_t)physical_page_alloc();
        if (phys == 0) {
            log_id_line("[smp] AP cpu_local alloc FAILED, leaving CPU offline: apic_id=",
                        g_cpus[i].apic_id);
            continue;
        }
        struct cpu_local *local = (struct cpu_local *)(hhdm + phys);
        zero_page(local);
        local->self = local;
        local->cpu_index = (uint32_t)i;
        local->processor_id = g_cpus[i].acpi_processor_id;
        local->is_bsp = 0;

        uint64_t stack_phys = (uint64_t)physical_page_alloc();
        if (stack_phys == 0) {
            log_id_line("[smp] AP boot stack alloc FAILED, leaving CPU offline: apic_id=",
                        g_cpus[i].apic_id);
            physical_page_free((void *)(uintptr_t)phys);
            continue;
        }
        uint64_t stack_top = hhdm + stack_phys + 4096;

        volatile uint64_t *tramp_cr3 = (volatile uint64_t *)(hhdm + 0x8000 + ((uint64_t)&smp_trampoline_data_cr3 - (uint64_t)smp_trampoline_start));
        volatile uint64_t *tramp_stack = (volatile uint64_t *)(hhdm + 0x8000 + ((uint64_t)&smp_trampoline_data_stack - (uint64_t)smp_trampoline_start));
        volatile uint64_t *tramp_entry = (volatile uint64_t *)(hhdm + 0x8000 + ((uint64_t)&smp_trampoline_data_entry - (uint64_t)smp_trampoline_start));
        volatile uint64_t *tramp_gs = (volatile uint64_t *)(hhdm + 0x8000 + ((uint64_t)&smp_trampoline_data_gs - (uint64_t)smp_trampoline_start));

        *tramp_cr3 = current_cr3;
        *tramp_stack = stack_top;
        *tramp_entry = (uint64_t)ap_main;
        *tramp_gs = (uint64_t)local;

        __atomic_store_n(&g_tramp_ack, 0, __ATOMIC_SEQ_CST);

        uint32_t apic_id = g_cpus[i].apic_id;
        lapic_write(0x310, apic_id << 24);
        lapic_write(0x300, 0x00004500);
        delay(10000);

        lapic_write(0x310, apic_id << 24);
        lapic_write(0x300, 0x00004608);
        delay(10000);

        if (!__atomic_load_n(&g_tramp_ack, __ATOMIC_SEQ_CST)) {
            /* Second SIPI: the Intel MP spec's prescribed retry. Skipped if the
             * first one already got the AP into ap_main. */
            lapic_write(0x310, apic_id << 24);
            lapic_write(0x300, 0x00004608);
        }

        /*
         * Wait for THIS AP to consume the trampoline block before rewriting it
         * for the next one. Bounded, not infinite: a CPU that ACPI reported but
         * that never starts must leave the machine bootable with the CPUs that
         * did, so this gives up and says so rather than hanging the kernel.
         */
        int spins = 0;
        while (!__atomic_load_n(&g_tramp_ack, __ATOMIC_SEQ_CST) && spins < 2000) {
            delay(10000);
            spins++;
        }
        if (!__atomic_load_n(&g_tramp_ack, __ATOMIC_SEQ_CST)) {
            log_id_line("[smp] AP did not acknowledge trampoline, giving up on apic_id=",
                        apic_id);
            continue;
        }

        g_cpus[i].local = local;
        g_cpus[i].is_online = 1;
        log_id_line("[smp] AP released: apic_id=", apic_id);
    }

    /*
     * Wait for every AP that acknowledged to finish its bring-up, then drop the
     * temporary identity map. Counting is_online rather than g_cpu_count - 1 so
     * a CPU we deliberately gave up on above cannot hang the boot here.
     */
    int expected_aps = 0;
    for (int i = 0; i < g_cpu_count; i++) {
        if (g_cpus[i].is_online && !g_cpus[i].is_bsp) {
            expected_aps++;
        }
    }
    while (__atomic_load_n(&g_aps_started, __ATOMIC_SEQ_CST) < expected_aps) {
        delay(1000);
    }

    pml4[0] = 0;
    /* Write CR3 back to itself, which FLUSHES the TLB. Merely reading CR3 (what
     * this used to do) flushes nothing, so the BSP kept a stale identity mapping
     * for the low 512 GB and a stray low-address dereference would silently
     * succeed instead of faulting. */
    __asm__ volatile ("mov %0, %%cr3" :: "r"(current_cr3) : "memory");

    uint64_t f_disc = serial_line_begin();
    serial_line_str("[smp] Discovered ");
    serial_line_dec64(g_cpu_count);
    serial_line_str(" total CPUs, ");
    serial_line_dec64((uint64_t)expected_aps + 1);
    serial_line_str(" online.\n");
    serial_line_end(f_disc);
}

void smp_register_cpu(uint32_t apic_id, uint32_t acpi_processor_id)
{
    if (g_cpu_count >= MAX_CPUS) {
        serial_write("[smp] WARNING: Exceeded MAX_CPUS. CPU ignored.\n");
        return;
    }
    g_cpus[g_cpu_count].apic_id = apic_id;
    g_cpus[g_cpu_count].acpi_processor_id = acpi_processor_id;
    g_cpus[g_cpu_count].is_bsp = 0;
    g_cpus[g_cpu_count].is_online = 0;
    g_cpus[g_cpu_count].local = (struct cpu_local *)0;
    g_cpu_count++;
}

/*
 * Per-CPU idle threads.
 *
 * Not a nicety — a correctness requirement of the preemptive path. Without one,
 * scheduler_pick_next_preempt() has nothing to return when the ready queue is
 * empty, so the CPU stays on whatever thread it interrupted. On one CPU that was
 * merely inelegant; on N CPUs it is wrong twice over:
 *
 *   - a thread that just marked itself BLOCKED and halted (sys_wait, sys_ipc_*)
 *     would be "resumed" by its own timer, i.e. a BLOCKED thread keeps a CPU;
 *   - t->on_cpu would never clear, so process_wait_threads_off_cpu() would spin
 *     forever and a reaped child's kernel stack could never be freed.
 *
 * An idle thread is never enqueued and is only ever picked by its OWN CPU
 * (cpu_local.idle), so it is the one thread in the system exempt from the shared
 * queue — which is exactly why it is safe for all N CPUs to have one each.
 *
 * They share one process whose cr3 stays 0, so arch_thread_switch() skips the
 * CR3 load for them (see vmm.c): idle runs in whatever address space the CPU was
 * already in, touching only kernel memory, which every address space maps.
 */
static struct process g_idle_proc;
static struct thread  g_idle_threads[MAX_CPUS];

static void idle_loop(void)
{
    /* `sti` inside the loop, not once before it: HLT with IF=0 is a dead CPU,
     * and re-asserting IF every iteration means no future entry path into this
     * thread can accidentally strand it. `sti; hlt` is race-free — x86 blocks
     * interrupts for exactly one instruction after STI, so the HLT is always
     * reached before a pending interrupt is taken. */
    for (;;) {
        __asm__ volatile ("sti; hlt");

        /* The kernel's only keyboard consumer. This is where kernel_main's
         * post-`sti` poll loop used to sit; v0.8 moves the BSP off that stack on
         * its first tick, so the drain has to live in a thread the scheduler
         * actually resumes. BSP-only keeps the lock-free ring single-consumer —
         * see keyboard.c. */
        if (get_cpu_local()->is_bsp) {
            keyboard_drain_echo();
        }
    }
}

void smp_start_scheduling(void)
{
    process_init(&g_idle_proc, "idle");

    int made = 0;
    for (int i = 0; i < g_cpu_count && i < MAX_CPUS; i++) {
        struct cpu_local *cl = g_cpus[i].local;
        if (!g_cpus[i].is_online || cl == (struct cpu_local *)0) {
            continue; /* CPU never came up — nothing to give an idle thread to */
        }

        struct thread *t = &g_idle_threads[i];
        if (!thread_create(t, &g_idle_proc)) {
            /* No kernel stack => no idle thread. Say so: this CPU would fall
             * back to resuming whoever it interrupted, which is exactly the
             * pre-v0.8 behaviour, so it must not pass silently. */
            log_id_line("[smp] idle-thread stack alloc FAILED for cpu_index=", (uint64_t)i);
            continue;
        }
        thread_prepare_preemptive_entry(t, idle_loop);
        cl->idle = t;
        made++;
    }

    log_id_line("[smp] idle threads created: ", (uint64_t)made);

    /* RELEASE: every store above (the idle threads' synthetic frames and each
     * cpu_local.idle) must be visible to an AP that observes the gate open. */
    __atomic_store_n(&g_smp_sched_live, 1, __ATOMIC_RELEASE);
    serial_write("[smp] scheduling gate OPEN: all online CPUs may now schedule\n");
}

/*
 * An AP's entire life. Entered from smp_trampoline.asm in long mode with paging
 * on, GS_BASE already pointing at `local`, and RSP on the 4 KiB boot stack
 * smp_init() allocated for it. Every step below is a precondition of the next.
 */
void ap_main(struct cpu_local *local)
{
    /* 1. Release the shared trampoline block. RSP and RDI are already loaded,
     *    so smp_init() may now rewrite it for the next AP. Must be first. */
    __atomic_store_n(&g_tramp_ack, 1, __ATOMIC_SEQ_CST);

    /* 2. This CPU's own GDT + TSS. Returns &that TSS's rsp0 — the slot
     *    tss_set_rsp0() must write on this CPU, because each CPU ltr's its own
     *    TSS and the ring3 -> ring0 stack switch reads THAT one. */
    extern uint64_t *gdt_init_ap(void);
    uint64_t *my_rsp0 = gdt_init_ap();

    /* 3. gdt_flush() reloaded the segment registers, which clobbered GS_BASE.
     *    Restore BOTH MSRs to the same pointer (the kernel's swapgs discipline:
     *    `mov %gs:0` must yield cpu_local regardless of swap state). Nothing
     *    between step 2 and here may call get_cpu_local(). */
    wrmsr(0xC0000101, (uint64_t)local);
    wrmsr(0xC0000102, (uint64_t)local);

    if (my_rsp0 == (uint64_t *)0) {
        /*
         * No per-CPU TSS => no valid ring0 stack for a ring3 -> ring0 crossing
         * on this CPU. tss_set_rsp0() would silently fall back to the BSP's TSS
         * and this CPU would take its next syscall on a stack the BSP is also
         * using. Park honestly and loudly instead of scheduling into corruption.
         */
        serial_write("[smp] AP GDT/TSS setup FAILED — parking this CPU (it will not schedule)\n");
        for (;;) {
            __asm__ volatile ("cli; hlt");
        }
    }
    local->tss_rsp0 = my_rsp0;

    /*
     * Phase 3 (ADR-0010 revisit): this CPU's own CR0/CR4 FPU state. GS_BASE
     * is live (step 3), so get_cpu_local() inside fpu_init_cpu() is valid.
     * Must happen before this CPU schedules any thread — with lazy FPU the
     * invariant is TS set and no owner, exactly what fpu_init_cpu leaves.
     */
    extern void fpu_init_cpu(void);
    fpu_init_cpu();

    /* 4. Interrupts: load the (global) IDT this CPU will use. idt_load(), not
     *    idt_init() — the descriptor table is shared and already built; only the
     *    IDTR is per-CPU. Re-running idt_init() here would rewrite live gates
     *    underneath the BSP. */
    extern void idt_load(void);
    idt_load();

    /* 5. Publish the address space this CPU is actually running in, BEFORE
     *    anything can call vmm_get_active_pml4_virt() on it (a #PF handler, a
     *    later sys_mmap_fb). Without this an AP would report the kernel
     *    template while its CR3 pointed elsewhere. */
    extern void vmm_cpu_init(void);
    vmm_cpu_init();

    /* 6. This CPU's LAPIC (per-CPU enable; the MMIO window is already mapped in
     *    the shared kernel higher half, so this is the cheap path). */
    lapic_init();
    local->lapic_id = lapic_read(0x020) >> 24;

    __atomic_add_fetch(&g_aps_started, 1, __ATOMIC_SEQ_CST);

    /* Atomic line: the APs run this concurrently with each other and with the
     * BSP's own bring-up logging. See serial.h — this marker is parsed by
     * tests/integration/v0.8_smp_test.py and must not be spliced. */
    uint64_t f_online = serial_line_begin();
    serial_line_str("[smp] AP online lapic_id=");
    serial_line_dec64(local->lapic_id);
    serial_line_str(" cpu_index=");
    serial_line_dec64(local->cpu_index);
    serial_line_str("\n");
    serial_line_end(f_online);

    /*
     * 7. Wait for the BSP to finish the single-threaded part of boot (the
     *    interrupts-masked selftests, INIT's spawn, the per-CPU idle threads).
     *    Arming the timer before this would put a second CPU into the scheduler
     *    while the BSP is still mutating kernel state that assumes it is alone,
     *    and would let a tick fire with cpu->idle still NULL.
     */
    while (!__atomic_load_n(&g_smp_sched_live, __ATOMIC_ACQUIRE)) {
        __asm__ volatile ("pause");
    }

    /* 8. Arm THIS CPU's preemption timer. From the first tick on, this AP runs
     *    timer_preempt_decide() exactly like the BSP: it pulls real threads off
     *    the shared ready queue and switches to them. This is the line that
     *    makes the machine actually multiprocessing. */
    lapic_timer_init(1000);

    /*
     * Atomic line, and this is the site that proved the hazard: every AP is
     * released from the gate above at the same instant, so all of them reach
     * this marker together. As three unlocked-between calls it emitted
     * "[smp] AP scheduling lapic_id=13" on a 4-CPU machine — one core's '1'
     * followed by another core's '3'. See serial.h.
     */
    uint64_t f_sched = serial_line_begin();
    serial_line_str("[smp] AP scheduling lapic_id=");
    serial_line_dec64(local->lapic_id);
    serial_line_str("\n");
    serial_line_end(f_sched);

    /*
     * 9. Idle until the first tick. `sti` is what arms preemption on this CPU;
     *    the tick then switches RSP to this CPU's idle thread (or a real thread
     *    if one is queued) and this boot stack is never used again.
     */
    for (;;) {
        __asm__ volatile ("sti; hlt");
    }
}
