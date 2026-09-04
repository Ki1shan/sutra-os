#include "../include/spinlock.h"
static spinlock_t serial_lock = SPINLOCK_INIT;
/*
 * kernel/drivers/serial.c
 *
 * Polling COM1 driver, standard 16550-compatible UART port layout
 * (COM1 base 0x3F8). This is the textbook OSDev COM1 init sequence —
 * disable interrupts, set baud divisor for 38400, 8N1, enable FIFO,
 * enable RTS/DSR — deterministic and well-documented across every major
 * hobby-OS reference, so this carries far less protocol-fidelity risk
 * than the Limine-specific code in this project (no bootloader-version
 * dependency at all: this is fixed x86 PC hardware behavior).
 */

#include "serial.h"
#include "../arch/x86_64/cpu/io.h"
#include <stdint.h>

#define COM1_PORT 0x3F8

static int serial_transmit_empty(void)
{
    return inb(COM1_PORT + 5) & 0x20;
}

void serial_init(void)
{
    outb(COM1_PORT + 1, 0x00); /* disable all interrupts on this UART */
    outb(COM1_PORT + 3, 0x80); /* enable DLAB to set baud divisor */
    outb(COM1_PORT + 0, 0x03); /* divisor low byte: 38400 baud */
    outb(COM1_PORT + 1, 0x00); /* divisor high byte */
    outb(COM1_PORT + 3, 0x03); /* 8 bits, no parity, 1 stop bit; DLAB off */
    outb(COM1_PORT + 2, 0xC7); /* enable FIFO, clear, 14-byte threshold */
    outb(COM1_PORT + 4, 0x0B); /* IRQs disabled, RTS/DSR set */
}

static void serial_put_byte(uint8_t b)
{
    while (!serial_transmit_empty()) {
        /* poll */
    }
    outb(COM1_PORT, b);
}

/*
 * The unlocked byte paths. Everything below is a caller of these: the public
 * one-shot functions wrap a single call in the lock, the serial_line_* bracket
 * holds the lock across several. Having exactly one copy of each byte loop is
 * what keeps the two entry styles from drifting apart.
 */
static void put_str(const char *str)
{
    for (const char *c = str; *c != '\0'; c++) {
        serial_put_byte((uint8_t)*c);
    }
}

static void put_hex64(uint64_t value)
{
    char buf[19]; /* "0x" + 16 hex digits + NUL */
    buf[0] = '0';
    buf[1] = 'x';
    for (int i = 0; i < 16; i++) {
        uint8_t nibble = (uint8_t)((value >> ((15 - i) * 4)) & 0xF);
        buf[2 + i] = (char)(nibble < 10 ? ('0' + nibble) : ('a' + (nibble - 10)));
    }
    buf[18] = '\0';
    put_str(buf);
}

static void put_dec64(uint64_t value)
{
    char buf[21]; /* max uint64 digits (20) + NUL */
    int pos = 20;
    buf[pos] = '\0';
    if (value == 0) {
        buf[--pos] = '0';
    } else {
        while (value > 0) {
            buf[--pos] = (char)('0' + (value % 10));
            value /= 10;
        }
    }
    put_str(&buf[pos]);
}

void serial_write(const char *str)
{
    uint64_t flags = spin_lock_irqsave(&serial_lock);
    put_str(str);
    spin_unlock_irqrestore(&serial_lock, flags);
}

/*
 * Counted write (v0.4 F-D). The bytes are emitted exactly as given, NUL or
 * not — see serial.h. Reads `buf` through a volatile pointer: the buffer is
 * typically a ring-3 page the kernel has just validated, and the volatile
 * qualifier also keeps -O2 from lowering the copy-to-UART loop into a library
 * call this freestanding kernel does not link (same discipline as the VMM's
 * zero-fill).
 */
void serial_write_len(const char *buf, uint64_t len)
{
    uint64_t flags = spin_lock_irqsave(&serial_lock);
    const volatile uint8_t *p = (const volatile uint8_t *)buf;
    for (uint64_t i = 0; i < len; i++) {
        serial_put_byte(p[i]);
    }
    spin_unlock_irqrestore(&serial_lock, flags);
}

/*
 * Moved here from vga_console.c in v0.2 — kernel/mm/memory.c needs the
 * same "print a number with no printf" capability for memory diagnostics,
 * and a second private copy would just be duplication for no reason.
 */
void serial_write_hex64(uint64_t value)
{
    uint64_t flags = spin_lock_irqsave(&serial_lock);
    put_hex64(value);
    spin_unlock_irqrestore(&serial_lock, flags);
}

void serial_write_dec64(uint64_t value)
{
    uint64_t flags = spin_lock_irqsave(&serial_lock);
    put_dec64(value);
    spin_unlock_irqrestore(&serial_lock, flags);
}

/* v0.8 SMP atomic multi-part line. Contract and rationale in serial.h. */
uint64_t serial_line_begin(void)
{
    return spin_lock_irqsave(&serial_lock);
}

void serial_line_str(const char *str)
{
    put_str(str);
}

void serial_line_dec64(uint64_t value)
{
    put_dec64(value);
}

void serial_line_hex64(uint64_t value)
{
    put_hex64(value);
}

void serial_line_end(uint64_t flags)
{
    spin_unlock_irqrestore(&serial_lock, flags);
}
