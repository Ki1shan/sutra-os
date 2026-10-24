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

void vga_console_get_framebuffer(uint64_t *phys_addr, uint64_t *width, uint64_t *height, uint64_t *pitch, uint64_t *bpp) {    if (!console_usable || !fb) {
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

/* Adopt a new framebuffer geometry after the display driver reprograms the
 * video mode (vbox_display_autofit). The LFB physical base does not move on a
 * VBE Dispi mode-set — only width/height/pitch change — so fb->address stays
 * valid; we just update the dimensions every drawer reads and recompute the
 * pixel stride. Called before INIT maps the framebuffer, so userspace lays out
 * at the new size. No-op if the console never came up. */
void vga_console_set_mode(uint64_t width, uint64_t height, uint64_t pitch)
{
    if (!console_usable || !fb) return;
    fb->width       = width;
    fb->height      = height;
    fb->pitch       = pitch;
    fb_pixel_stride = (uint32_t)(pitch / 4);
    serial_write("[vga_console] mode adopted ");
    serial_write_dec64(width);
    serial_write("x");
    serial_write_dec64(height);
    serial_write(" pitch ");
    serial_write_dec64(pitch);
    serial_write("\n");
}


extern const uint8_t _binary_splash_bgra_start[];

void vga_console_draw_splash(void) {
    if (!fb || !console_usable) return;
    int splash_w = 1280;
    int splash_h = 720;
    int start_x = (fb->width - splash_w) / 2;
    int start_y = (fb->height - splash_h) / 2;
    uint32_t *fb_ptr = (uint32_t *)fb->address;
    const uint32_t *splash_ptr = (const uint32_t *)_binary_splash_bgra_start;
    for (int y = 0; y < splash_h; y++) {
        int screen_y = start_y + y;
        if (screen_y < 0 || screen_y >= (int)fb->height) continue;
        for (int x = 0; x < splash_w; x++) {
            int screen_x = start_x + x;
            if (screen_x < 0 || screen_x >= (int)fb->width) continue;
            fb_ptr[screen_y * fb_pixel_stride + screen_x] = splash_ptr[y * splash_w + x];
        }
    }
}
void vga_fill_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t color) {
    if (!fb || !console_usable) return;
    uint32_t *pixels = (uint32_t *)fb->address;
    for (uint32_t iy = y; iy < y + h && iy < fb->height; iy++) {
        for (uint32_t ix = x; ix < x + w && ix < fb->width; ix++) {
            pixels[iy * fb_pixel_stride + ix] = color;
        }
    }
}

/* ---- v0.8: honest boot-progress screen -------------------------------------
 * Shares the 8x16 font with INIT (user/font_data.h) and the same baked logo
 * asset, so when INIT takes over at ~92% the screen does not visibly change
 * except the bar/percentage advancing. The framebuffer word is XRGB
 * (0x00RRGGBB) — identical convention to user/init.c's draw_bitmap. */
#include "../../user/font_data.h"   /* static font_bitmap[128][16] (data only) */
extern const uint8_t _binary_bootlogo_bgra_start[];

#define BOOT_LOGO_W 340
#define BOOT_LOGO_H 440
#define BOOT_LOGO_Y 55
#define BOOT_BAR_W  460
#define BOOT_BAR_H  16
#define BOOT_BAR_Y  560

static void boot_blit_logo(void) {
    int lx = ((int)fb->width - BOOT_LOGO_W) / 2;
    const uint8_t *src = _binary_bootlogo_bgra_start;   /* RGBA byte order */
    uint32_t *px = (uint32_t *)fb->address;
    for (int y = 0; y < BOOT_LOGO_H; y++) {
        int sy = BOOT_LOGO_Y + y;
        if (sy < 0 || sy >= (int)fb->height) continue;
        for (int x = 0; x < BOOT_LOGO_W; x++) {
            int sx = lx + x;
            if (sx < 0 || sx >= (int)fb->width) continue;
            int i = (y * BOOT_LOGO_W + x) * 4;
            uint32_t r = src[i], g = src[i+1], b = src[i+2], a = src[i+3];
            if (a == 0) continue;
            uint32_t *d = &px[sy * fb_pixel_stride + sx];
            if (a == 255) { *d = (r << 16) | (g << 8) | b; }
            else {
                uint32_t bg = *d, br = (bg>>16)&0xFF, bgc = (bg>>8)&0xFF, bb = bg&0xFF;
                *d = (((r*a + br*(255-a))/255) << 16)
                   | (((g*a + bgc*(255-a))/255) << 8)
                   |  ((b*a + bb*(255-a))/255);
            }
        }
    }
}

/* One 8x16 shared-font glyph at integer scale (color = 0x00RRGGBB). */
static void boot_glyph(int dx, int dy, char c, uint32_t color, int scale) {
    if (c < 0) return;
    const unsigned char (*glyph)[8] = font_bitmap[(int)(unsigned char)c];
    uint32_t *px = (uint32_t *)fb->address;
    uint32_t cr = (color >> 16) & 0xFFu;
    uint32_t cg = (color >> 8) & 0xFFu;
    uint32_t cb = color & 0xFFu;
    for (int gy = 0; gy < 16; gy++) {
        for (int gx = 0; gx < 8; gx++) {
            uint32_t alpha = glyph[gy][gx];
            if (alpha == 0u) continue;
            for (int sy = 0; sy < scale; sy++) {
                for (int sx = 0; sx < scale; sx++) {
                    int rx = dx + gx * scale + sx;
                    int ry = dy + gy * scale + sy;
                    if (rx >= 0 && rx < (int)fb->width &&
                        ry >= 0 && ry < (int)fb->height) {
                        uint32_t *dst = &px[ry * fb_pixel_stride + rx];
                        if (alpha == 255u) {
                            *dst = color;
                        } else {
                            uint32_t bg = *dst;
                            uint32_t br = (bg >> 16) & 0xFFu;
                            uint32_t bgc = (bg >> 8) & 0xFFu;
                            uint32_t bb = bg & 0xFFu;
                            *dst = (((cr * alpha + br * (255u - alpha)) / 255u) << 16) |
                                   (((cg * alpha + bgc * (255u - alpha)) / 255u) << 8) |
                                    ((cb * alpha + bb * (255u - alpha)) / 255u);
                        }
                    }
                }
            }
        }
    }
}

static int g_boot_painted = 0;

void vga_boot_progress(int pct) {
    if (!fb || !console_usable) return;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;

    if (!g_boot_painted) {
        uint32_t *px = (uint32_t *)fb->address;
        for (uint64_t y = 0; y < fb->height; y++)
            for (uint64_t x = 0; x < fb->width; x++)
                px[y * fb_pixel_stride + x] = 0x00000000;
        boot_blit_logo();
        g_boot_painted = 1;
    }

    int bx = ((int)fb->width - BOOT_BAR_W) / 2 - 40;
    vga_fill_rect(bx - 2, BOOT_BAR_Y - 2, BOOT_BAR_W + 4, BOOT_BAR_H + 4, 0x00203040); /* track border */
    vga_fill_rect(bx, BOOT_BAR_Y, BOOT_BAR_W, BOOT_BAR_H, 0x00081018);                 /* track fill  */
    int fw = (BOOT_BAR_W * pct) / 100;
    if (fw > 0) vga_fill_rect(bx, BOOT_BAR_Y, fw, BOOT_BAR_H, 0x0000E5FF);             /* progress    */

    /* "NN%" cyan, scale 2, right of the bar. */
    char buf[5]; int n = 0; char tmp[4]; int t = 0; int v = pct;
    if (v == 0) tmp[t++] = '0';
    while (v > 0) { tmp[t++] = (char)('0' + v % 10); v /= 10; }
    while (t > 0) buf[n++] = tmp[--t];
    buf[n++] = '%'; buf[n] = 0;
    int tx = bx + BOOT_BAR_W + 20, ty = BOOT_BAR_Y - 8;
    vga_fill_rect(tx, ty, 4 * 8 * 2, 16 * 2, 0x00000000);   /* clear stale digits */
    for (int k = 0; k < n; k++)
        boot_glyph(tx + k * 8 * 2, ty, buf[k], 0x0000E5FF, 2);
}
