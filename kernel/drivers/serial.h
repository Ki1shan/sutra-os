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
 * Write exactly `len` bytes (v0.4 F-D). Unlike serial_write(), this does NOT
 * stop at a NUL — it is the primitive a `write` syscall needs, because a
 * ring-3-supplied buffer is a counted byte range, not a C string, and may
 * legitimately contain embedded NULs or no terminator at all. serial_write()
 * is now a thin NUL-scanning wrapper over the same byte path.
 */
void serial_write_len(const char *buf, uint64_t len);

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
