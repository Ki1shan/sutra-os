/*
 * kernel/drivers/serial.h
 *
 * Minimal polling COM1 (16550-compatible UART) driver. Debug output only
 * — see ADR for why this exists alongside VGA rather than instead of it.
 */

#ifndef BUDDY_SERIAL_H
#define BUDDY_SERIAL_H

#include <stdint.h>

void serial_init(void);
void serial_write(const char *str);

/*
 * Diagnostic formatting helpers — no libc, no printf in this freestanding
 * kernel, so anything that wants to log a number needs these. Originally
 * private to vga_console.c (framebuffer diagnostics only); promoted to
 * shared serial API in v0.2 since kernel/mm/memory.c needs them too and
 * duplicating them a second time would be the wrong call.
 */
void serial_write_hex64(uint64_t value);
void serial_write_dec64(uint64_t value);

#endif /* BUDDY_SERIAL_H */
