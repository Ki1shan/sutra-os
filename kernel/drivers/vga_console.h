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
void vga_console_draw_splash(void);

/* Adopt a new framebuffer geometry after a VBE mode-set (dynamic resize). The
 * LFB base is unchanged; only width/height/pitch move. */
void vga_console_set_mode(uint64_t width, uint64_t height, uint64_t pitch);

/* Real boot-progress screen (honest: driven by kernel_main's actual init
 * milestones, not a timer). First call paints black + the SUTRA logo once;
 * every call updates the bar + percentage to `pct` (clamped 0..100). INIT.ELF
 * continues the SAME visual from ~92% to 100% before the desktop composites. */
void vga_boot_progress(int pct);
