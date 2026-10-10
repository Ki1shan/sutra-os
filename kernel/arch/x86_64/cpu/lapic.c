#include "lapic.h"
#include "../acpi/acpi.h"
#include "../mm/vmm.h"
extern void serial_write(const char *);
extern void serial_write_hex64(uint64_t);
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

static uint32_t *lapic_base_ptr = 0;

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
    
    // V0.7: Isolated LAPIC Timer calibration logic.
    // In a full implementation, we would calibrate the LAPIC ticks per second
    // against the RTC, PIT, or ACPI PM timer. For now, we compute a safe
    // static divider to keep the scheduler ticking reliably.
    (void)frequency_hz;
    
    lapic_write(LAPIC_TDCR, 0x03); // Divide by 16
    lapic_write(LAPIC_TIMER, 32 | 0x20000); // Vector 32, Periodic mode
    lapic_write(LAPIC_TICR, 0x200000); // Initial count
}

void lapic_eoi(void) {
    lapic_write(LAPIC_EOI, 0);
}
