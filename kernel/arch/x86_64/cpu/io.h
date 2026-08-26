/*
 * kernel/arch/x86_64/cpu/io.h
 *
 * The single home for x86 programmed-I/O port primitives.
 *
 * Before v0.5 these `inb`/`outb` were copy-pasted as `static inline` into three
 * separate files — kernel/drivers/serial.c, kernel/arch/x86_64/cpu/timer.c, and
 * kernel/arch/x86_64/cpu/pic.c — each an identical private copy. v0.5 G-A
 * consolidates them here (rule 6, modular boundaries; rule 7, root-cause rather
 * than a fourth copy) and adds the wider accessors the v0.5 device drivers need:
 * the ATA PIO data register at 0x1F0 is 16-bit (`inw`/`outw`), and PCI config
 * space at 0xCF8/0xCFC is 32-bit (`inl`/`outl`).
 *
 * Header-only `static inline`: every translation unit inlines directly to the
 * one-instruction `in`/`out` with no call and no external linkage. Because they
 * are `inline`, a .c that includes this header but uses only some widths raises
 * no `-Wextra` "defined but not used" warning (GCC exempts `static inline`) — so
 * the complete primitive set can live in one place without forcing every caller
 * to use all of it.
 *
 * Arch-specific by nature: x86 port I/O has no portable meaning, hence this
 * lives under arch/x86_64/cpu/ rather than in the arch-neutral kernel/include/.
 * The asm constraints match the pre-consolidation copies byte-for-byte
 * ("a" = AL/AX/EAX, "Nd" = an immediate port for constants <=255 or DX
 * otherwise), so this is a pure move for the existing byte accessors.
 */

#ifndef BUDDY_IO_H
#define BUDDY_IO_H

#include <stdint.h>

static inline void outb(uint16_t port, uint8_t val)
{
    __asm__ volatile ("outb %0, %1" : : "a"(val), "Nd"(port));
}

static inline uint8_t inb(uint16_t port)
{
    uint8_t ret;
    __asm__ volatile ("inb %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}

static inline void outw(uint16_t port, uint16_t val)
{
    __asm__ volatile ("outw %0, %1" : : "a"(val), "Nd"(port));
}

static inline uint16_t inw(uint16_t port)
{
    uint16_t ret;
    __asm__ volatile ("inw %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}

static inline void outl(uint16_t port, uint32_t val)
{
    __asm__ volatile ("outl %0, %1" : : "a"(val), "Nd"(port));
}

static inline uint32_t inl(uint16_t port)
{
    uint32_t ret;
    __asm__ volatile ("inl %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}

/*
 * Legacy I/O delay: a write to the conventionally-unused port 0x80. Gives a
 * slow device (the 8259 PIC between ICW writes; some legacy controllers) a full
 * bus cycle to settle. Moved here verbatim from pic.c, which is now a caller.
 */
static inline void io_wait(void)
{
    outb(0x80, 0);
}

#endif /* BUDDY_IO_H */
