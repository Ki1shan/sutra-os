#include "lapic.h"
#include "../acpi/acpi.h"
#include "../mm/vmm.h"
#include "../../../drivers/serial.h"
#include "io.h"
#include "smp.h"
#include "timer.h"
#define HIGHER_HALF_OFFSET 0xffff800000000000ULL

#define LAPIC_ID            0x0020
#define LAPIC_VER           0x0030
#define LAPIC_TPR           0x0080
#define LAPIC_EOI           0x00B0
#define LAPIC_LDR           0x00D0
#define LAPIC_DFR           0x00E0
#define LAPIC_SIVR          0x00F0
#define LAPIC_ISR           0x0100
#define LAPIC_TMR           0x0180
#define LAPIC_IRR           0x0200
#define LAPIC_ESR           0x0280
#define LAPIC_ICRLO         0x0300
#define LAPIC_ICRHI         0x0310
#define LAPIC_TIMER         0x0320
#define LAPIC_PCINT         0x0340
#define LAPIC_LINT0         0x0350
#define LAPIC_LINT1         0x0360
#define LAPIC_ERROR         0x0370
#define LAPIC_TICR          0x0380
#define LAPIC_TCCR          0x0390
#define LAPIC_TDCR          0x03E0
#define PIT_CHANNEL0_DATA   0x40
#define PIT_COMMAND         0x43
#define PIT_BASE_FREQUENCY  1193182u
#define PIT_CALIBRATION_PERIODS 10u
#define PIT_CALIBRATION_POLL_LIMIT 1000000u
#define LAPIC_TIMER_VECTOR  32u
#define LAPIC_TIMER_MASK    0x10000u
#define LAPIC_TIMER_LEGACY_COUNT 0x200000u

static uint32_t *lapic_base_ptr = 0;
static volatile uint32_t g_timer_calibration_state;
static uint32_t g_lapic_ticks_per_second;

static uint16_t pit_channel0_read_count(void)
{
    outb(PIT_COMMAND, 0x00);
    uint8_t low = inb(PIT_CHANNEL0_DATA);
    uint8_t high = inb(PIT_CHANNEL0_DATA);
    return (uint16_t)low | (uint16_t)((uint16_t)high << 8);
}

static int pit_channel0_wait_periods(uint32_t divisor, uint32_t periods)
{
    uint16_t threshold = (uint16_t)(divisor / 2u);
    if (threshold == 0u) return 0;

    for (uint32_t period = 0; period < periods; period++) {
        uint32_t polls;
        for (polls = 0; polls < PIT_CALIBRATION_POLL_LIMIT; polls++) {
            if (pit_channel0_read_count() < threshold) break;
            __asm__ volatile ("pause");
        }
        if (polls == PIT_CALIBRATION_POLL_LIMIT) return 0;

        for (polls = 0; polls < PIT_CALIBRATION_POLL_LIMIT; polls++) {
            if (pit_channel0_read_count() > threshold) break;
            __asm__ volatile ("pause");
        }
        if (polls == PIT_CALIBRATION_POLL_LIMIT) return 0;
    }
    return 1;
}

static int lapic_calibrate_ticks_per_second(uint32_t *ticks_per_second)
{
    uint32_t pit_hz = timer_get_frequency();
    if (!ticks_per_second || pit_hz == 0u) return 0;
    uint32_t pit_divisor = PIT_BASE_FREQUENCY / pit_hz;
    if (pit_divisor == 0u) return 0;

    lapic_write(LAPIC_TDCR, 0x03u);
    lapic_write(LAPIC_TIMER, LAPIC_TIMER_VECTOR | LAPIC_TIMER_MASK);
    lapic_write(LAPIC_TICR, UINT32_MAX);
    uint32_t start = lapic_read(LAPIC_TCCR);
    if (start == 0u ||
        !pit_channel0_wait_periods(pit_divisor,
                                   PIT_CALIBRATION_PERIODS)) {
        lapic_write(LAPIC_TICR, 0u);
        return 0;
    }

    uint32_t end = lapic_read(LAPIC_TCCR);
    lapic_write(LAPIC_TICR, 0u);
    if (end >= start) return 0;

    uint32_t elapsed = start - end;
    uint64_t denominator = (uint64_t)pit_divisor *
                           PIT_CALIBRATION_PERIODS;
    uint64_t rate = ((uint64_t)elapsed * PIT_BASE_FREQUENCY +
                     denominator / 2u) / denominator;
    if (rate == 0u || rate > UINT32_MAX) return 0;
    *ticks_per_second = (uint32_t)rate;
    return 1;
}

static int lapic_timer_calibration_get(uint32_t *ticks_per_second)
{
    uint32_t expected = 0u;
    if (__atomic_compare_exchange_n(&g_timer_calibration_state, &expected, 1u,
                                    0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        uint32_t measured = 0u;
        if (lapic_calibrate_ticks_per_second(&measured)) {
            g_lapic_ticks_per_second = measured;
            __atomic_store_n(&g_timer_calibration_state, 2u, __ATOMIC_RELEASE);
            uint64_t flags = serial_line_begin();
            serial_line_str("[lapic] timer calibrated; divided ticks/sec=");
            serial_line_dec64(measured);
            serial_line_str("\n");
            serial_line_end(flags);
            *ticks_per_second = measured;
            return 1;
        }
        __atomic_store_n(&g_timer_calibration_state, 3u, __ATOMIC_RELEASE);
        serial_write("[lapic] ERROR: PIT-referenced timer calibration failed\n");
        return 0;
    }

    uint32_t state;
    do {
        state = __atomic_load_n(&g_timer_calibration_state, __ATOMIC_ACQUIRE);
        if (state == 1u) __asm__ volatile ("pause");
    } while (state == 1u);
    if (state != 2u) return 0;
    *ticks_per_second = g_lapic_ticks_per_second;
    return 1;
}

static uint32_t lapic_online_cpu_count(void)
{
    uint32_t count = 0u;
    for (int i = 0; i < g_cpu_count && i < MAX_CPUS; i++) {
        if (g_cpus[i].is_online) count++;
    }
    return count == 0u ? 1u : count;
}

uint32_t lapic_read(uint32_t reg) {
    if (!lapic_base_ptr) return 0;
    return *((volatile uint32_t *)((uint8_t *)lapic_base_ptr + reg));
}

void lapic_write(uint32_t reg, uint32_t val) {
    if (!lapic_base_ptr) return;
    *((volatile uint32_t *)((uint8_t *)lapic_base_ptr + reg)) = val;
}

#define LAPIC_VIRT_BASE 0xFFFFC00000000000ULL

void lapic_init(void) {
    if (acpi_lapic_base == 0) {
        serial_write("[lapic] LAPIC base not found.\n");
        return;
    }

    /*
     * v0.8 SMP: every CPU calls this, but the MMIO window only needs mapping
     * once — LAPIC_VIRT_BASE lands in PML4 slot 384, i.e. the kernel higher
     * half that vmm_new_address_space() clones into every address space, so
     * the single mapping the BSP authors is visible from every CPU in every
     * address space (which is what lets a CPU EOI while running a user CR3).
     * Each CPU's accesses through that one VA reach its OWN LAPIC: the
     * hardware decodes it per-core. Only the per-CPU enable below must be
     * repeated.
     */
    if (lapic_base_ptr != 0) {
        lapic_write(LAPIC_SIVR, lapic_read(LAPIC_SIVR) | 0x1FF);
        lapic_write(LAPIC_TPR, 0);   /* accept all interrupt priorities — see below */
        return;
    }

    // V0.7 Hardening: Map LAPIC securely as Strong Uncacheable (UC) using
    // a dedicated virtual address, avoiding the cacheable HHDM.
    extern uint64_t *vmm_get_active_pml4_virt(void);
    extern int vmm_map(uint64_t *, uint64_t, uint64_t, uint64_t);
    
    if (!vmm_map(vmm_get_active_pml4_virt(), LAPIC_VIRT_BASE, acpi_lapic_base & ~0xFFFULL, VMM_PRESENT | VMM_WRITE | VMM_PCD | VMM_PWT)) {
        serial_write("[lapic] PANIC: Failed to map LAPIC MMIO!\n");
        return;
    }
    serial_write("[lapic] MMIO explicitly mapped as Strong Uncacheable (PCD|PWT) at VA ");
    serial_write_hex64(LAPIC_VIRT_BASE);
    serial_write("\n");
    
    // The APIC registers might not be perfectly 4K aligned if acpi_lapic_base isn't
    lapic_base_ptr = (uint32_t *)(LAPIC_VIRT_BASE + (acpi_lapic_base & 0xFFFULL));
    
    // Enable LAPIC (set bit 8 of SIVR) and set Spurious Interrupt Vector to 0xFF
    lapic_write(LAPIC_SIVR, lapic_read(LAPIC_SIVR) | 0x1FF);

    /*
     * Clear the Task Priority Register. TPR is never written elsewhere, so it
     * keeps whatever value the previous owner of this LAPIC left in it: an AP's
     * LAPIC is reset to TPR=0 by INIT-SIPI so it accepts every vector, but the
     * BSP's LAPIC carries the firmware/bootloader's TPR — if that is >= 0x20 it
     * silently blocks priority class 2 (vector 32, the LAPIC timer), so the BSP
     * arms its periodic timer, enables interrupts, and never takes a single tick
     * while the APs schedule normally. TPR=0 = accept all priorities.
     */
    lapic_write(LAPIC_TPR, 0);
    
    serial_write("[lapic] Local APIC initialized.\n");
}

void lapic_timer_init(uint32_t frequency_hz) {
    if (!lapic_base_ptr) return;

    uint32_t ticks_per_second = 0u;
    uint32_t initial_count = LAPIC_TIMER_LEGACY_COUNT;
    if (frequency_hz != 0u &&
        lapic_timer_calibration_get(&ticks_per_second)) {
        uint32_t calibrated_count =
            lapic_timer_count_for_rate(ticks_per_second, frequency_hz);
        uint32_t aggregate_hz =
            timer_aggregate_frequency_hz(frequency_hz,
                                         lapic_online_cpu_count());
        if (calibrated_count != 0u && aggregate_hz != 0u) {
            initial_count = calibrated_count;
            timer_set_frequency_hz(aggregate_hz);
        } else {
            timer_set_frequency_hz(0u);
            serial_write("[lapic] ERROR: calibrated timer frequency is out of range\n");
        }
    } else {
        timer_set_frequency_hz(0u);
    }

    lapic_write(LAPIC_TDCR, 0x03u);
    lapic_write(LAPIC_TIMER, LAPIC_TIMER_VECTOR | 0x20000u);
    lapic_write(LAPIC_TICR, initial_count);
}

void lapic_eoi(void) {
    lapic_write(LAPIC_EOI, 0);
}
