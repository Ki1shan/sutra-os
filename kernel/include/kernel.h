/*
 * kernel/include/kernel.h
 *
 * Shared declarations for the v0.1 kernel. Deliberately tiny: v0.1 has
 * three subsystems (console, serial, kernel_main) and no cross-cutting
 * abstractions to speak of yet.
 */

#ifndef BUDDY_KERNEL_H
#define BUDDY_KERNEL_H

#include <stddef.h>
#include <stdint.h>

/* kernel/core/kernel_main.c */
void kernel_main(void);

/* kernel/drivers/vga_console.c */
void vga_console_init(void);
void vga_console_write(const char *str);

/* kernel/drivers/serial.c */
void serial_init(void);
void serial_write(const char *str);

/* Architecture-specific safe halt. Defined in kernel/arch/x86_64/cpu. */
_Noreturn void arch_halt_forever(void);

#endif /* BUDDY_KERNEL_H */
