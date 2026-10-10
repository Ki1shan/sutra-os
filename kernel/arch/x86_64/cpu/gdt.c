/*
 * kernel/arch/x86_64/cpu/gdt.c
 *
 * v0.4 F-A: build and install the kernel-owned GDT + TSS. See gdt.h for
 * the selector layout and the reasoning. This file is the hardware-wiring
 * half; the pure descriptor encoders it uses are in gdt.h and are
 * host-tested (tests/kernel/test_gdt.c). The lgdt / segment reload / ltr
 * sequence itself is proven only by a real QEMU boot.
 */

#include "gdt.h"
#include "../../../drivers/serial.h"
#include "../../../include/cpu_local.h" /* v0.8 SMP: tss_set_rsp0 targets THIS CPU's TSS */
#include <stdint.h>
#include <stddef.h>

/*
 * 64-bit Task State Segment (Intel SDM Vol.3 "64-Bit Mode Task State
 * Segment"). Only RSP0 and the I/O-map base matter to us right now: RSP0
 * is the stack the CPU switches to when an interrupt/trap crosses from
 * ring 3 into ring 0. Packed because RSP0 sits at offset 4 (deliberately
 * unaligned in the architectural layout).
 */
struct tss {
    uint32_t reserved0;
    uint64_t rsp0;
    uint64_t rsp1;
    uint64_t rsp2;
    uint64_t reserved1;
    uint64_t ist1;
    uint64_t ist2;
    uint64_t ist3;
    uint64_t ist4;
    uint64_t ist5;
    uint64_t ist6;
    uint64_t ist7;
    uint64_t reserved2;
    uint16_t reserved3;
    uint16_t iomap_base;
} __attribute__((packed));

struct gdt_layout {
    uint64_t null;
    uint64_t kcode;
    uint64_t kdata;
    uint64_t udata;
    uint64_t ucode;
    struct gdt_tss_descriptor tss;   /* offset 0x28 — matches GDT_SEL_TSS */
} __attribute__((packed));

struct gdtr {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed));

/* All in .bss: zero-initialized, so the many unused TSS fields are
 * correctly zero without needing a freestanding memset. */
static struct gdt_layout gdt;
static struct tss        tss;

/* The TSS layout is hardware-mandated and must stay `packed`, which drops its
 * alignment to 1. We hand the CPU and the per-CPU-local the address of the
 * 64-bit `rsp0` slot (at offset 4); x86_64 performs unaligned 8-byte accesses
 * in hardware, so these &tss.rsp0 / &ap_tss->rsp0 pointers are safe. Silence
 * the (correct-in-general, moot-here) packed-member address warning. */
#pragma GCC diagnostic ignored "-Waddress-of-packed-member"

/*
 * Dedicated ring-0 stack loaded into TSS.RSP0. Not exercised until ring 3
 * exists (F-C) — set up now so the TSS is complete and `ltr` loads a
 * fully-valid segment. 16 KiB, 16-byte aligned per the SysV ABI.
 */
static uint8_t ring0_stack[16384] __attribute__((aligned(16)));

/* kernel/arch/x86_64/cpu/gdt_flush.asm */
extern void gdt_flush(const void *gdtr_ptr, uint64_t code_sel, uint64_t data_sel);
extern void tss_flush(uint16_t tss_selector);

/*
 * v0.8 SMP: writes THIS CPU's TSS.rsp0, not "the" TSS.
 *
 * Each AP loads its own TSS (gdt_init_ap below), so the ring3 -> ring0 stack
 * switch reads a different TSS on every CPU. Before this, arch_thread_switch()
 * always poked the BSP's `tss` above — which was invisible to every AP, so an
 * AP running a ring-3 thread would have taken its next syscall/interrupt on
 * whatever stale RSP0 gdt_init_ap() happened to install, i.e. one fixed stack
 * shared by every thread that CPU ever ran. That is silent kernel-stack
 * corruption, and it is why real ring-3 scheduling on APs needs this.
 *
 * cpu_local->tss_rsp0 is published by gdt_init() for the BSP and by ap_main()
 * for each AP. The NULL fallback is not error-swallowing: it is the genuine
 * pre-cpu_local boot window (and the host tests' zeroed mock), where the BSP's
 * own TSS is by definition the right target — identical to the old behaviour.
 */
void tss_set_rsp0(uint64_t rsp0)
{
    uint64_t *slot = get_cpu_local() ? get_cpu_local()->tss_rsp0 : (uint64_t *)0;
    if (slot == (uint64_t *)0) {
        slot = &tss.rsp0;
    }
    *slot = rsp0;
}

static inline uint16_t read_cs(void)
{
    uint16_t v;
    __asm__ volatile ("mov %%cs, %0" : "=r"(v));
    return v;
}

static inline uint16_t read_ss(void)
{
    uint16_t v;
    __asm__ volatile ("mov %%ss, %0" : "=r"(v));
    return v;
}

void gdt_init(void)
{
    gdt.null  = 0;
    gdt.kcode = gdt_encode_descriptor(0, 0xFFFFF, 0x9A, 0xA); /* P,DPL0,code,64-bit */
    gdt.kdata = gdt_encode_descriptor(0, 0xFFFFF, 0x92, 0xC); /* P,DPL0,data,RW    */
    gdt.udata = gdt_encode_descriptor(0, 0xFFFFF, 0xF2, 0xC); /* P,DPL3,data,RW    */
    gdt.ucode = gdt_encode_descriptor(0, 0xFFFFF, 0xFA, 0xA); /* P,DPL3,code,64-bit */

    /* Ring-0 stack for future ring-3 -> ring-0 transitions. */
    uint64_t rsp0 = (uint64_t)(uintptr_t)ring0_stack + sizeof(ring0_stack);
    rsp0 &= ~(uint64_t)0xF;
    tss.rsp0 = rsp0;
    tss.iomap_base = (uint16_t)sizeof(struct tss); /* == limit+1 => no I/O bitmap */

    gdt_encode_tss_descriptor(&gdt.tss, (uint64_t)(uintptr_t)&tss,
                              (uint32_t)(sizeof(struct tss) - 1));

    struct gdtr gdtr;
    gdtr.limit = (uint16_t)(sizeof(gdt) - 1);
    gdtr.base  = (uint64_t)(uintptr_t)&gdt;

    /* v0.8 SMP: publish the BSP's TSS.rsp0 slot BEFORE gdt_flush(), because
     * gdt_flush reloads the segment registers and that clobbers GS_BASE —
     * get_cpu_local() is unusable until kernel_main re-writes the MSR. */
    if (get_cpu_local()) {
        get_cpu_local()->tss_rsp0 = &tss.rsp0;
    }

    /* Selector values are passed in from C so this file is the single
     * source of truth for them (the asm never hardcodes selectors —
     * same anti-"two sources of truth" discipline as the IDT CS fix). */
    gdt_flush(&gdtr, GDT_SEL_KCODE, GDT_SEL_KDATA);
    tss_flush((uint16_t)GDT_SEL_TSS);

    serial_write("[gdt] loaded kernel GDT @ ");
    serial_write_hex64((uint64_t)(uintptr_t)&gdt);
    serial_write(" (limit ");
    serial_write_dec64(sizeof(gdt) - 1);
    serial_write(")\n[gdt] reloaded segments under our GDT: CS=");
    serial_write_hex64(read_cs());
    serial_write(" SS=");
    serial_write_hex64(read_ss());
    serial_write("\n[gdt] TSS loaded (TR=");
    serial_write_hex64(GDT_SEL_TSS);
    serial_write("), RSP0=");
    serial_write_hex64(tss.rsp0);
    serial_write("\n");
}

#include "../../../mm/pmm.h"

/*
 * Build and load a per-AP GDT + TSS. Returns a pointer to THIS AP's
 * TSS.rsp0 field, which the caller must store in its cpu_local so
 * tss_set_rsp0() retargets to it — without that, the AP would keep taking
 * every ring3 -> ring0 transition on the single fixed stack allocated below,
 * no matter which thread it is running.
 *
 * Returning the pointer (rather than exposing `struct tss`) keeps the TSS
 * layout private to this file, which is the reason it was file-static.
 */
uint64_t *gdt_init_ap(void)
{
    // Allocate 1 page for GDT and TSS
    uint64_t phys = (uint64_t)physical_page_alloc();
    if (phys == 0) {
        serial_write("[gdt] AP GDT page allocation FAILED\n");
        return (uint64_t *)0;
    }
    uint64_t virt = pmm_hhdm_offset() + phys;
    
    struct gdt_layout *ap_gdt = (struct gdt_layout *)virt;
    struct tss *ap_tss = (struct tss *)(virt + sizeof(struct gdt_layout));
    
    // Clear them
    
    for(uint64_t _i=0; _i<4096; _i++) { ((volatile uint8_t*)ap_gdt)[_i] = 0; }
    
    ap_gdt->null  = 0;
    ap_gdt->kcode = gdt_encode_descriptor(0, 0xFFFFF, 0x9A, 0xA);
    ap_gdt->kdata = gdt_encode_descriptor(0, 0xFFFFF, 0x92, 0xC);
    ap_gdt->udata = gdt_encode_descriptor(0, 0xFFFFF, 0xF2, 0xC);
    ap_gdt->ucode = gdt_encode_descriptor(0, 0xFFFFF, 0xFA, 0xA);
    
    uint64_t stack_phys = (uint64_t)physical_pages_alloc_contiguous(4); // 16KB stack
    if (stack_phys == 0) {
        /* Do not fabricate an RSP0: an AP whose ring0 stack is a bogus HHDM
         * address would triple-fault on its first ring3 -> ring0 crossing. */
        serial_write("[gdt] AP ring0 stack allocation FAILED\n");
        physical_page_free((void *)phys);
        return (uint64_t *)0;
    }
    uint64_t rsp0 = pmm_hhdm_offset() + stack_phys + (4096 * 4);
    ap_tss->rsp0 = rsp0;
    ap_tss->iomap_base = (uint16_t)sizeof(struct tss);
    
    gdt_encode_tss_descriptor(&ap_gdt->tss, (uint64_t)ap_tss, (uint32_t)(sizeof(struct tss) - 1));
    
    struct gdtr gdtr;
    gdtr.limit = (uint16_t)(sizeof(struct gdt_layout) - 1);
    gdtr.base  = (uint64_t)ap_gdt;
    
    gdt_flush(&gdtr, GDT_SEL_KCODE, GDT_SEL_KDATA);
    tss_flush((uint16_t)GDT_SEL_TSS);

    return &ap_tss->rsp0;
}
