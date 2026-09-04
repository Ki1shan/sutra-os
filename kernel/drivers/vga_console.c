#include "../include/spinlock.h"
static spinlock_t vga_lock = SPINLOCK_INIT;
/*
 * kernel/drivers/vga_console.c
 *
 * Framebuffer console (replaces the earlier direct-0xB8000 VGA text-mode
 * driver — see git history and ADR notes for why: base revision 3+ does
 * not guarantee low-memory identity mapping, and a real framebuffer is
 * the only console approach that works reliably across QEMU and
 * VirtualBox at once).
 *
 * Design constraints carried over unchanged from the original v0.1 scope:
 * no scrolling, no terminal, no input — just enough to draw a fixed
 * two-line boot message legibly and prove kernel_main() was reached.
 */

#include "vga_console.h"
#include "serial.h"
#include "../include/limine.h"
#include <stddef.h>
#include <stdint.h>

extern volatile struct limine_framebuffer_request framebuffer_request;

/* Integer scale factor applied to the 8x8 font. 8x8 at 1x is unreadably
 * small on a real display; 3x (24x24 per glyph) is legible without
 * pulling in a real font system. Tune here if needed — it's the only
 * knob Priority 4 (readability) actually needs. */
#define FONT_SCALE 3
#define FONT_WIDTH  8
#define FONT_HEIGHT 8

#define FG_COLOR 0xFFFFFFFFU /* white: valid regardless of R/G/B mask layout */
#define BG_COLOR 0x00000000U /* black: same reasoning */

static struct limine_framebuffer *fb = NULL;
static uint32_t fb_pixel_stride = 0; /* pixels per row = pitch / bytes-per-pixel */
static uint64_t cursor_x = 0;
static uint64_t cursor_y = 0;
static int console_usable = 0; /* if framebuffer setup fails, writes become no-ops */

/* Diagnostic number formatting (serial_write_hex64/dec64) moved to
 * serial.h/serial.c in v0.2 — kernel/mm/memory.c needs the same
 * capability, so this is now shared public API instead of a private
 * copy here. */

/*
 * Priority 2 (handoff doc): print exactly what VirtualBox/QEMU actually
 * hand us, rather than assuming. Runs once, before any drawing.
 */
static void log_framebuffer_diagnostics(void)
{
    struct limine_framebuffer_response *resp = framebuffer_request.response;

    serial_write("[vga_console] framebuffer diagnostics:\n");

    if (resp == NULL) {
        serial_write("[vga_console]   response is NULL (Limine did not honor the request)\n");
        return;
    }

    serial_write("[vga_console]   framebuffer_count = ");
    serial_write_dec64(resp->framebuffer_count);
    serial_write("\n");

    if (resp->framebuffer_count == 0 || resp->framebuffers == NULL) {
        serial_write("[vga_console]   no framebuffers provided\n");
        return;
    }

    struct limine_framebuffer *f = resp->framebuffers[0];

    serial_write("[vga_console]   address    = ");
    serial_write_hex64((uint64_t)(uintptr_t)f->address);
    serial_write("\n[vga_console]   width      = ");
    serial_write_dec64(f->width);
    serial_write("\n[vga_console]   height     = ");
    serial_write_dec64(f->height);
    serial_write("\n[vga_console]   pitch      = ");
    serial_write_dec64(f->pitch);
    serial_write("\n[vga_console]   bpp        = ");
    serial_write_dec64(f->bpp);
    serial_write("\n[vga_console]   mem_model  = ");
    serial_write_dec64(f->memory_model);
    serial_write("\n[vga_console]   red_mask   = size ");
    serial_write_dec64(f->red_mask_size);
    serial_write(" shift ");
    serial_write_dec64(f->red_mask_shift);
    serial_write("\n[vga_console]   green_mask = size ");
    serial_write_dec64(f->green_mask_size);
    serial_write(" shift ");
    serial_write_dec64(f->green_mask_shift);
    serial_write("\n[vga_console]   blue_mask  = size ");
    serial_write_dec64(f->blue_mask_size);
    serial_write(" shift ");
    serial_write_dec64(f->blue_mask_shift);
    serial_write("\n");
}

/* ---- minimal 8x8 font: covers every glyph the boot message has ever used ----
 *
 * Originally built for "BUDDY KERNEL v0.1\nBoot successful.\n" — this
 * comment's character list describes that ORIGINAL v0.1 set, kept for
 * history. It is NOT a live description of the current message's
 * requirements: v0.2 added '2', v0.3 added '3' (see
 * kernel/core/kernel_main.c for the actual current string, and this
 * file's own get_glyph() switch for the actual current coverage — do
 * not trust this comment over either of those). Both additions were
 * verified via an automated case-coverage check before shipping (see
 * git history / v0.2 and v0.3 implementation-status docs) rather than
 * assumed — this comment going stale while the code stayed correct is
 * exactly why that automated check exists instead of relying on
 * comments like this one.
 *
 * Original v0.1 character set required: space B U D Y K E R N L v 0 . 1
 * o t s u c f l. glyph_unknown exists only as a dev-time safety net for
 * a message that adds a character nobody added a glyph for — it should
 * never actually be hit by any message whose coverage was verified.
 */

static const uint8_t glyph_space[8]  = {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00};
static const uint8_t glyph_B[8]      = {0x7C,0x42,0x42,0x7C,0x42,0x42,0x7C,0x00};
static const uint8_t glyph_U[8]      = {0x42,0x42,0x42,0x42,0x42,0x42,0x3C,0x00};
static const uint8_t glyph_D[8]      = {0x78,0x44,0x42,0x42,0x42,0x44,0x78,0x00};
static const uint8_t glyph_Y[8]      = {0x42,0x42,0x24,0x18,0x18,0x18,0x18,0x00};
static const uint8_t glyph_K[8]      = {0x44,0x48,0x50,0x60,0x50,0x48,0x44,0x00};
static const uint8_t glyph_E[8]      = {0x7E,0x40,0x40,0x7C,0x40,0x40,0x7E,0x00};
static const uint8_t glyph_e_lower[8]= {0x00,0x00,0x3C,0x42,0x7E,0x40,0x3C,0x00};
static const uint8_t glyph_R[8]      = {0x7C,0x42,0x42,0x7C,0x48,0x44,0x42,0x00};
static const uint8_t glyph_N[8]      = {0x42,0x62,0x52,0x4A,0x46,0x42,0x42,0x00};
static const uint8_t glyph_L[8]      = {0x40,0x40,0x40,0x40,0x40,0x40,0x7E,0x00};
static const uint8_t glyph_v_lower[8]= {0x42,0x42,0x42,0x24,0x24,0x18,0x18,0x00};
static const uint8_t glyph_0[8]      = {0x3C,0x42,0x42,0x42,0x42,0x42,0x3C,0x00};
static const uint8_t glyph_1[8]      = {0x18,0x38,0x18,0x18,0x18,0x18,0x3C,0x00};
static const uint8_t glyph_2[8]      = {0x3C,0x42,0x02,0x0C,0x30,0x40,0x7E,0x00};
static const uint8_t glyph_3[8]      = {0x3C,0x42,0x02,0x1C,0x02,0x42,0x3C,0x00};
static const uint8_t glyph_dot[8]    = {0x00,0x00,0x00,0x00,0x00,0x18,0x18,0x00};
static const uint8_t glyph_o_lower[8]= {0x00,0x00,0x3C,0x66,0x66,0x66,0x3C,0x00};
static const uint8_t glyph_t_lower[8]= {0x10,0x38,0x10,0x10,0x10,0x12,0x0C,0x00};
static const uint8_t glyph_s_lower[8]= {0x00,0x3C,0x40,0x38,0x04,0x04,0x78,0x00};
static const uint8_t glyph_u_lower[8]= {0x00,0x00,0x42,0x42,0x42,0x46,0x3A,0x00};
static const uint8_t glyph_c_lower[8]= {0x00,0x00,0x3C,0x42,0x40,0x42,0x3C,0x00};
static const uint8_t glyph_f_lower[8]= {0x0C,0x10,0x10,0x3C,0x10,0x10,0x10,0x00};
static const uint8_t glyph_l_lower[8]= {0x10,0x10,0x10,0x10,0x10,0x10,0x18,0x00};
static const uint8_t glyph_unknown[8]= {0x00,0x7E,0x42,0x42,0x42,0x42,0x7E,0x00};

static const uint8_t *get_glyph(char c)
{
    switch (c) {
        case ' ': return glyph_space;
        case 'B': return glyph_B;
        case 'U': return glyph_U;
        case 'D': return glyph_D;
        case 'Y': return glyph_Y;
        case 'K': return glyph_K;
        case 'E': return glyph_E;
        case 'e': return glyph_e_lower;
        case 'R': return glyph_R;
        case 'N': return glyph_N;
        case 'L': return glyph_L;
        case 'v': return glyph_v_lower;
        case '0': return glyph_0;
        case '1': return glyph_1;
        case '2': return glyph_2;
        case '3': return glyph_3;
        case '.': return glyph_dot;
        case 'o': return glyph_o_lower;
        case 't': return glyph_t_lower;
        case 's': return glyph_s_lower;
        case 'u': return glyph_u_lower;
        case 'c': return glyph_c_lower;
        case 'f': return glyph_f_lower;
        case 'l': return glyph_l_lower;
        default:  return glyph_unknown;
    }
}

static void draw_glyph(const uint8_t *glyph, uint64_t px, uint64_t py)
{
    volatile uint32_t *pixels = (volatile uint32_t *)fb->address;

    for (int row = 0; row < FONT_HEIGHT; row++) {
        uint8_t bits = glyph[row];
        for (int col = 0; col < FONT_WIDTH; col++) {
            uint32_t color = (bits & (0x80 >> col)) ? FG_COLOR : BG_COLOR;
            for (int sy = 0; sy < FONT_SCALE; sy++) {
                uint64_t y = py + (uint64_t)(row * FONT_SCALE + sy);
                if (y >= fb->height) continue;
                for (int sx = 0; sx < FONT_SCALE; sx++) {
                    uint64_t x = px + (uint64_t)(col * FONT_SCALE + sx);
                    if (x >= fb->width) continue;
                    pixels[y * fb_pixel_stride + x] = color;
                }
            }
        }
    }
}

void vga_console_init(void)
{
    log_framebuffer_diagnostics();

    struct limine_framebuffer_response *resp = framebuffer_request.response;
    if (resp == NULL || resp->framebuffer_count == 0 || resp->framebuffers == NULL) {
        serial_write("[vga_console] no usable framebuffer; VGA output disabled, serial only\n");
        console_usable = 0;
        return;
    }

    fb = resp->framebuffers[0];

    if (fb->address == NULL || fb->bpp != 32) {
        serial_write("[vga_console] framebuffer present but bpp != 32; VGA output disabled\n");
        console_usable = 0;
        return;
    }

    /* Priority 3: pitch is in BYTES and is not guaranteed to equal
     * width * 4 (row padding is legal). Row stride in PIXELS must be
     * derived from pitch, not assumed from width. */
    fb_pixel_stride = (uint32_t)(fb->pitch / 4);

    /* Clear to background. */
    volatile uint32_t *pixels = (volatile uint32_t *)fb->address;
    for (uint64_t y = 0; y < fb->height; y++) {
        for (uint64_t x = 0; x < fb->width; x++) {
            pixels[y * fb_pixel_stride + x] = BG_COLOR;
        }
    }

    cursor_x = 0;
    cursor_y = 0;
    console_usable = 1;
}

void vga_console_write(const char *str)
{
    if (!console_usable) {
        return; /* framebuffer unavailable — serial remains the source of truth */
    }
    uint64_t flags = spin_lock_irqsave(&vga_lock);

    for (const char *c = str; *c != '\0'; c++) {
        if (*c == '\n') {
            cursor_x = 0;
            cursor_y += FONT_HEIGHT * FONT_SCALE;
            continue;
        }

        if (cursor_x + (FONT_WIDTH * FONT_SCALE) > fb->width) {
            cursor_x = 0;
            cursor_y += FONT_HEIGHT * FONT_SCALE;
        }
        if (cursor_y + (FONT_HEIGHT * FONT_SCALE) > fb->height) {
            break; /* off bottom of screen: no scrolling in v0.1, stop drawing */
        }

        draw_glyph(get_glyph(*c), cursor_x, cursor_y);
        cursor_x += FONT_WIDTH * FONT_SCALE;
    }
    spin_unlock_irqrestore(&vga_lock, flags);
}

void vga_console_get_framebuffer(uint64_t *phys_addr, uint64_t *width, uint64_t *height, uint64_t *pitch, uint64_t *bpp) {
    if (!console_usable || !fb) {
        if (phys_addr) *phys_addr = 0;
        return;
    }
    // Convert the virtual HHDM address back to a physical address so it can be mapped into user-space
    extern uint64_t pmm_virt_to_phys(const void *);
    if (phys_addr) *phys_addr = pmm_virt_to_phys(fb->address);
    if (width) *width = fb->width;
    if (height) *height = fb->height;
    if (pitch) *pitch = fb->pitch;
    if (bpp) *bpp = fb->bpp;
}

