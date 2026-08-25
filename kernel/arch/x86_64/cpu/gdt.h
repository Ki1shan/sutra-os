/*
 * kernel/arch/x86_64/cpu/gdt.h
 *
 * v0.4 F-A: kernel-owned Global Descriptor Table + Task State Segment.
 *
 * Until v0.4 the kernel ran on the GDT Limine happened to leave in place
 * (runtime CS was 0x28). That is fine for ring-0-only code, but the
 * kernel/userspace boundary this milestone builds needs descriptors we
 * own and control: kernel + user code/data segments (the user ones at
 * DPL 3) and a TSS whose RSP0 is the kernel stack the CPU switches to on
 * a ring 3 -> ring 0 transition.
 *
 * Selector layout is deliberately chosen to be SYSCALL/SYSRET-compatible
 * so a later stage (F-D) can add fast syscalls without reshuffling the
 * table (SYSRET in 64-bit mode computes SS = STAR[63:48]+8 and
 * CS = STAR[63:48]+16, which requires user-data immediately below
 * user-code):
 *
 *   0x00  null
 *   0x08  kernel code   (DPL 0, 64-bit)
 *   0x10  kernel data   (DPL 0)
 *   0x18  user   data   (DPL 3)
 *   0x20  user   code   (DPL 3, 64-bit)
 *   0x28  TSS           (16-byte system descriptor, spans 0x28..0x37)
 *
 * The descriptor ENCODERS below are pure arithmetic and are host-tested
 * directly (tests/kernel/test_gdt.c) — the same "make the logic
 * hardware-independent so it can be really executed in a test" discipline
 * used for the PMM and the scheduler decision core. The hardware wiring
 * (lgdt / segment reload / ltr) lives in gdt.c + gdt_flush.asm and is
 * proven only by a real QEMU boot, like every other piece of privileged
 * setup in this project.
 */

#ifndef BUDDY_GDT_H
#define BUDDY_GDT_H

#include <stdint.h>

#define GDT_SEL_NULL   0x00u
#define GDT_SEL_KCODE  0x08u
#define GDT_SEL_KDATA  0x10u
#define GDT_SEL_UDATA  0x18u
#define GDT_SEL_UCODE  0x20u
#define GDT_SEL_TSS    0x28u

/*
 * A 64-bit TSS descriptor is a 16-byte SYSTEM descriptor (two GDT slots):
 * the normal 8 bytes plus an extra 8 bytes carrying base bits [63:32].
 */
struct gdt_tss_descriptor {
    uint64_t low;
    uint64_t high;
} __attribute__((packed));

/*
 * Encode one standard 8-byte segment descriptor.
 *   access: P|DPL|S|Type          (e.g. 0x9A kernel code, 0x92 kernel data,
 *                                   0xFA user code, 0xF2 user data)
 *   flags : 4-bit nibble {G,D/B,L,AVL} occupying bits [55:52]
 *
 * Bit layout of the returned little-endian qword:
 *   [15:0]  limit[15:0]     [31:16] base[15:0]    [39:32] base[23:16]
 *   [47:40] access          [51:48] limit[19:16]  [55:52] flags
 *   [63:56] base[31:24]
 */
static inline uint64_t gdt_encode_descriptor(uint32_t base, uint32_t limit,
                                             uint8_t access, uint8_t flags)
{
    uint64_t d = 0;
    d |= (uint64_t)(limit & 0xFFFFu);
    d |= (uint64_t)(base & 0xFFFFu) << 16;
    d |= (uint64_t)((base >> 16) & 0xFFu) << 32;
    d |= (uint64_t)access << 40;
    d |= (uint64_t)((limit >> 16) & 0xFu) << 48;
    d |= (uint64_t)(flags & 0xFu) << 52;
    d |= (uint64_t)((base >> 24) & 0xFFu) << 56;
    return d;
}

/*
 * Encode a 16-byte 64-bit-TSS system descriptor. access = 0x89
 * (P=1, DPL=0, S=0, type=0x9 "available 64-bit TSS"); granularity nibble
 * is 0 so the limit is a byte count (the TSS is ~104 bytes, well under
 * 1 MiB, so byte granularity is correct — never set G here).
 */
static inline void gdt_encode_tss_descriptor(struct gdt_tss_descriptor *out,
                                             uint64_t base, uint32_t limit)
{
    uint64_t low = 0;
    low |= (uint64_t)(limit & 0xFFFFu);
    low |= (uint64_t)(base & 0xFFFFu) << 16;
    low |= (uint64_t)((base >> 16) & 0xFFu) << 32;
    low |= (uint64_t)0x89u << 40;
    low |= (uint64_t)((limit >> 16) & 0xFu) << 48;
    /* flags nibble left 0: G=0 (byte-granular), the rest reserved for TSS */
    low |= (uint64_t)((base >> 24) & 0xFFu) << 56;
    out->low  = low;
    out->high = (base >> 32) & 0xFFFFFFFFu;
}

/* Build, load, and activate the kernel GDT + TSS. Reloads CS/SS to the
 * kernel selectors above and loads the task register. Prints serial
 * evidence of the reloaded selectors. */
void gdt_init(void);

/* Set the kernel stack the CPU loads on a ring 3 -> ring 0 transition.
 * Unused until ring 3 exists (F-C); provided now so the TSS is complete. */
void tss_set_rsp0(uint64_t rsp0);

#endif /* BUDDY_GDT_H */
