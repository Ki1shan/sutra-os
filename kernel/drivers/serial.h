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

/*
 * v0.8 SMP: atomic multi-part lines.
 *
 * Every function above takes serial_lock for the duration of ONE call. That is
 * enough to keep two CPUs from interleaving mid-byte, and it was enough when
 * only the BSP ever logged. It is NOT enough now: a line like
 *
 *     serial_write("[smp] AP scheduling lapic_id="); serial_write_dec64(id);
 *     serial_write("\n");
 *
 * is three separate acquisitions, so a second CPU is free to emit its own line
 * in between and the two get shredded into each other. This is not cosmetic —
 * three APs released together by the scheduling gate produced the literal line
 * "[smp] AP scheduling lapic_id=13" on a four-CPU machine (a '1' from one core,
 * a '3' from another), which is an lapic_id that does not exist, and every
 * integration test in this repo parses this channel.
 *
 * So: hold the lock across the WHOLE line.
 *
 *     uint64_t f = serial_line_begin();
 *     serial_line_str("[smp] AP scheduling lapic_id=");
 *     serial_line_dec64(id);
 *     serial_line_str("\n");
 *     serial_line_end(f);
 *
 * Rules, because the lock is a plain non-recursive spinlock:
 *   - Between begin() and end() call ONLY serial_line_*. serial_write() and
 *     friends would try to take the same lock and deadlock this CPU.
 *   - Every begin() must reach its end() on all paths. No early return, no
 *     unbounded loop, nothing that can fault in between.
 * Both are checkable by eye at each call site, which is why this is an explicit
 * bracket rather than a recursive lock with per-CPU owner tracking: the latter
 * would make the kernel's most primitive debug facility depend on cpu_local
 * being live, and serial_write() runs before that is true.
 *
 * begin() keeps IF=0 for the whole bracket (spin_lock_irqsave), so this CPU
 * cannot be interrupted mid-line and re-enter through an ISR's own logging —
 * the same-CPU half of the hazard is closed by construction, not by convention.
 */
uint64_t serial_line_begin(void);
void serial_line_str(const char *str);
void serial_line_dec64(uint64_t value);
void serial_line_hex64(uint64_t value);
void serial_line_end(uint64_t flags);

#endif /* BUDDY_SERIAL_H */
