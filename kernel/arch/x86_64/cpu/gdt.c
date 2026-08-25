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

/*
 * Dedicated ring-0 stack loaded into TSS.RSP0. Not exercised until ring 3
 * exists (F-C) — set up now so the TSS is complete and `ltr` loads a
 * fully-valid segment. 16 KiB, 16-byte aligned per the SysV ABI.
 */
static uint8_t ring0_stack[16384] __attribute__((aligned(16)));

/* kernel/arch/x86_64/cpu/gdt_flush.asm */
extern void gdt_flush(const void *gdtr_ptr, uint64_t code_sel, uint64_t data_sel);
extern void tss_flush(uint16_t tss_selector);

void tss_set_rsp0(uint64_t rsp0)
{
    tss.rsp0 = rsp0;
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
