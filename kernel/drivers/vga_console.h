/*
 * kernel/drivers/vga_console.h
 *
 * Minimal framebuffer console (Limine framebuffer request, not direct
 * 0xB8000 VGA text memory — see vga_console.c for why that changed).
 * Not a terminal: no scrolling, no cursor tracking beyond a simple
 * write position, no input. Its only job is proving visibly that
 * kernel_main() was reached, per v0.1 scope. Filename kept as
 * vga_console.* for continuity with existing includes/build rules;
 * content is now framebuffer-based.
 */

#ifndef BUDDY_VGA_CONSOLE_H
#define BUDDY_VGA_CONSOLE_H

void vga_console_init(void);
void vga_console_write(const char *str);

#endif /* BUDDY_VGA_CONSOLE_H */
