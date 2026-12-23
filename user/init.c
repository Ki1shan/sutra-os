/* user/init.c — SUTRA OS Desktop Environment (v0.9 Functional Rebuild)
 *
 * Single-process graphical shell with window management, dock, Quick Access,
 * system telemetry, and real input handling. Renders to a 1280x720 framebuffer
 * using a static backbuffer with dirty-rectangle optimisation.
 */
#include "gui.h"
#include "font_data.h"
#include "sutra.h"
#include "assets.h"
#include "statusglyphs.h"
#include "ai_ast.h"     /* real AST encode/decode — same code the service uses */
#include "ai_tools.h"   /* stable opcode names for approval descriptions       */
#include "ai_ipc.h"     /* chunked desktop<->service IPC transport             */
#include "nl_read.h"    /* deterministic natural-language file-view parser    */
#include "sutra.c"

#define MAX_WINDOWS 16
#define SCREEN_W fb_info.width
#define SCREEN_H fb_info.height

/* ---- kernel data structures ---- */
/* MUST match kernel/proc/procstat.h exactly: 4*8 + 2*4 + 16 = 56 bytes, no
 * padding. name is PROC_NAME_MAX (16). A wrong size here mis-strides the array
 * the kernel copies out, so every record after the first would be garbage. */
struct proc_stat_rec {
    uint64_t pid;
    uint64_t ticks;
    uint64_t caps;
    uint64_t threads_live;
    uint32_t state;
    uint32_t threads_total;
    char     name[16];
};

static inline int64_t sys_proc_stat(void *buf, uint64_t cap) {
    int64_t ret;
    __asm__ volatile("int $0x80" : "=a"(ret) : "a"(19), "D"(buf), "S"(cap) : "memory");
    return ret;
}
static inline int64_t sys_dir_list(const char *path, char *buf, uint32_t cap) {
    int64_t ret;
    __asm__ volatile("int $0x80" : "=a"(ret) : "a"(20), "D"(path), "S"(buf), "d"(cap) : "memory");
    return ret;
}
/* SYS_MKDIR=46: create the directory at absolute `path`. 0 on success, -errno
 * otherwise (INIT holds CAP_FS_WRITE so the capability gate lets it through). */
static inline int64_t sys_mkdir(const char *path) {
    int64_t ret;
    __asm__ volatile("int $0x80" : "=a"(ret) : "a"(46), "D"(path) : "memory");
    return ret;
}

/* ---- window type ---- */
typedef struct window {
    int id;
    int x, y, w, h;
    char title[64];
    int is_visible;
    int is_focused;
    int is_minimized;
    int saved_x, saved_y, saved_w, saved_h;
    int is_maximized;
    int app_chrome;   /* 1 = app window (min/max/close controls); 0 = launcher/panel, no controls (e.g. Quick Access) */
    void (*draw_cb)(struct window *win, uint32_t *buf, int pitch);
    void (*kbd_cb)(struct window *win, char c);
    void (*click_cb)(struct window *win, int mx, int my);
    struct window *next;
    char text_buf[4096];
    int text_len;
    int scroll_offset;
} window_t;

#define WALLPAPER_W 1280
#define WALLPAPER_H 720

/* ---- state ---- */
static int time_24hr = 1;
/* Timezone offset in hours applied to the displayed clock only. The CMOS RTC has
 * no timezone; this is pure presentation (range clamped -12..+14 when adjusted). */
static int tz_offset_hours = 0;

/* MUST match kernel/drivers/rtc.h field order exactly. rtc_read() copies the
 * kernel layout byte-for-byte; a reversed struct here reads year's low byte as
 * seconds, etc. — a garbage clock. */
struct rtc_time {
    uint16_t year;
    uint8_t  month;
    uint8_t  day;
    uint8_t  hour;
    uint8_t  minute;
    uint8_t  second;
};
static inline int sys_rtc_read(struct rtc_time *out) {
    int64_t ret;
    __asm__ volatile("int $0x80" : "=a"(ret) : "a"(41), "D"(out) : "memory");
    return ret;
}

static inline void sys_sys_stat(uint64_t *stats) {
    __asm__ volatile("int $0x80" : : "a"(42), "D"(stats) : "memory");
}

/* sys_net_state() (rax=36, real NIC up/down) already provided by sutra.c. */

/* Net socket syscalls: defined (non-static) in sutra.c, declared here so the
 * desktop can drive the SAME proven DNS->TCP->GET->recv path net_test.elf proved.
 * Numbers live in sutra.c; do not re-encode them here. */
int sys_socket(void);
int sys_connect(int fd, uint32_t ip, uint16_t port);
int sys_send(int fd, const void *buf, uint32_t len);
int sys_recv(int fd, void *buf, uint32_t len);
int sys_dns_resolve(const char *hostname, uint32_t *out_ip);
int sys_socket_close(int fd);

#include "tls.h"     /* real TLS 1.3 client (uses the net syscalls above) */
#include "recycle_bin.h"  /* Recycle Bin policy (rb_delete/rb_restore/rb_empty/rb_list); linked from user/recycle_bin.c */

/* Monotonic uptime in ms since timer init (SYS_UPTIME_MS=23). */
static inline uint64_t sys_uptime_ms(void) {
    uint64_t ret;
    __asm__ volatile("int $0x80" : "=a"(ret) : "a"(23) : "memory");
    return ret;
}

/* Real CPU brand string from CPUID leaves 0x80000002-4 (report-only syscall 43).
 * Writes up to cap bytes (NUL-terminated) into buf; returns bytes written or <0. */
static inline int64_t sys_cpu_brand(char *buf, uint64_t cap) {
    int64_t ret;
    __asm__ volatile("int $0x80" : "=a"(ret) : "a"(43), "D"(buf), "S"(cap) : "memory");
    return ret;
}

/* Real CPU utilisation (report-only syscall 47): fills out2[0]=busy_ticks,
 * out2[1]=total_ticks (monotonic preempt-tick counters). Returns 0 on success.
 * The desktop derives a load % from the delta between samples — no fabrication. */
static inline int sys_cpu_util(uint64_t *out2) {
    int64_t ret;
    __asm__ volatile("int $0x80" : "=a"(ret) : "a"(47), "D"(out2) : "memory");
    return (int)ret;
}

/* Real volume capacity (report-only syscall 48): fills out2[0]=total_bytes,
 * out2[1]=free_bytes of the mounted FAT volume (free-cluster walk in the kernel).
 * Returns 0 on success, <0 if nothing is mounted or the FAT read failed. */
static inline int sys_disk_stat(uint64_t *out2) {
    int64_t ret;
    __asm__ volatile("int $0x80" : "=a"(ret) : "a"(48), "D"(out2) : "memory");
    return (int)ret;
}

/* Global window pointers — used by dock/quick access click handlers */
static window_t *w_term = 0;
static window_t *w_fm   = 0;
static window_t *w_code = 0;
static window_t *w_sys  = 0;
static window_t *w_cap  = 0;
static window_t *w_ai   = 0;
static window_t *w_set  = 0;
static window_t *w_apps = 0;   /* dynamic app launcher (discovers /APPS) */
static window_t *w_qa   = 0;   /* Quick Access panel (top-left S glyph opens it) */
static window_t *w_mem  = 0;   /* AI Memory: browse saved chat history from disk  */
static window_t *w_bin  = 0;   /* Recycle Bin: lists /BIN, restore + empty (see bin_draw) */
static void dock_toggle(window_t *w);   /* fwd: defined with the event loop below */

/* Recycle Bin UI state. The Bin itself is the real /BIN dir + /BIN/INDEX.TSV
 * managed by user/recycle_bin.c; these arrays are just the cached listing the
 * window draws + hit-tests (refreshed from rb_list on demand). */
#define BIN_MAX 24
static char bin_ids[BIN_MAX][12];    /* numeric bin id (matches rb_* alias) */
static char bin_orig[BIN_MAX][96];   /* original absolute path recorded at delete */
static int  bin_num = -1;            /* -1 = needs refresh */
static char bin_status[64] = "";     /* real last-op result shown in the window */
static int  bin_confirm_empty = 0;   /* 1 = "Permanently delete all in Bin?" modal is up */
/* Desktop double-click debounce for the single Bin icon. */
static uint64_t last_bin_click = 0;

extern const uint8_t _binary_splash_bgra_start[];
extern const uint8_t _binary_bootlogo_bgra_start[];   /* glowing SUTRA logo (RGBA 340x440) */
#define MAX_FB_WIDTH  3840u
#define MAX_FB_HEIGHT 2160u
static struct fb_info fb_info;
static uint32_t *fb_front;
static uint32_t fb_back[MAX_FB_WIDTH * MAX_FB_HEIGHT];

window_t windows[MAX_WINDOWS];
int num_windows = 0;
window_t *win_head = 0;
window_t *win_tail = 0;

static int cursor_x = 640;
static int cursor_y = 360;
static int old_cursor_x = 640;
static int old_cursor_y = 360;
static int cursor_down = 0;
/* 1 when the host composites the hardware cursor (VMMDev absolute accepted): we
 * then skip drawing our own arrow so there is exactly one, zero-lag cursor.
 * Stays 0 under QEMU / no-VMMDev, where the software cursor is the only one. */
static int host_draws_cursor = 0;
static int wifi_panel_visible = 0;   /* top-bar Wi-Fi glyph -> network status popup */
static int g_caret_blink = 1;        /* toggled on the idle refresh so the chat input caret blinks */
static window_t *drag_win = 0;
static int drag_off_x = 0;
static int drag_off_y = 0;
/* A title-bar mousedown arms a drag, but the window only starts MOVING once the
 * pointer travels past DRAG_THRESH px. Below that it stays a stationary click, so
 * a double-click (restore-from-maximized) is not eaten by 1px mouse jitter turning
 * the first click into a drag that un-maximizes the window. */
static int drag_start_x = 0;
static int drag_start_y = 0;
static int drag_active  = 0;
#define DRAG_THRESH 4
/* Resize: window being resized by its bottom-right corner. */
static window_t *resize_win = 0;
/* Double-click detection (iteration-based; the loop has no wall clock).
 * ponytail: iteration heuristic; upgrade to ms if a timer syscall is wired. */
static window_t *last_click_win = 0;
static uint64_t last_click_tick = 0;
#define WIN_MIN_W 160
#define WIN_MIN_H 100
#define DBLCLICK_TICKS 12

static int clip_x = 0, clip_y = 0, clip_w = 1280, clip_h = 720;
static uint64_t ui_events = 0;
static int theme_alpha = 240;

static int dirty_x1 = 1280, dirty_y1 = 720, dirty_x2 = 0, dirty_y2 = 0;
static void term_print(const char *msg);

/* Right-click context menu state */
static int ctx_menu_visible = 0;
static int ctx_menu_x = 0, ctx_menu_y = 0;
/* Alt key state for Alt+Tab */
static int alt_held = 0;

/* ---- modifier bits from keyboard driver ---- */
#define MOD_SHIFT 1
#define MOD_CTRL  2
#define MOD_ALT   4
#define MOD_GUI   8

/* Tab scancode */
#define SC_TAB   0x0F
#define SC_F4    0x3E
#define SC_ESC   0x01

/* Instrumentation */
static uint64_t stat_events = 0;
static uint64_t stat_yields = 0;

/* ================================================================
 *  Drawing primitives
 * ================================================================ */
static void mark_dirty(int x, int y, int w, int h) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (w <= 0 || h <= 0) return;
    if (x + w > (int)fb_info.width) w = fb_info.width - x;
    if (y + h > (int)fb_info.height) h = fb_info.height - y;
    if (w <= 0 || h <= 0) return;
    if (x < dirty_x1) dirty_x1 = x;
    if (y < dirty_y1) dirty_y1 = y;
    if (x + w > dirty_x2) dirty_x2 = x + w;
    if (y + h > dirty_y2) dirty_y2 = y + h;
}
static void mark_window_dirty(window_t *win) {
    mark_dirty(win->x, win->y, win->w + 10, win->h + 10);
}
static void mark_all_dirty(void) {
    dirty_x1 = 0; dirty_y1 = 0; dirty_x2 = fb_info.width; dirty_y2 = fb_info.height;
}

static void desktop_clamp_window(window_t *win)
{
    int max_w = (int)SCREEN_W - 16;
    int max_h = (int)SCREEN_H - 52;
    if (win->is_maximized) {
        win->x = 180;
        win->y = 38;
        win->w = (int)SCREEN_W - 360;
        win->h = (int)SCREEN_H - 128;
        if (win->saved_w > max_w) win->saved_w = max_w;
        if (win->saved_h > max_h) win->saved_h = max_h;
        if (win->saved_x + win->saved_w > (int)SCREEN_W)
            win->saved_x = (int)SCREEN_W - win->saved_w;
        if (win->saved_y + win->saved_h > (int)SCREEN_H)
            win->saved_y = (int)SCREEN_H - win->saved_h;
        if (win->saved_x < 0) win->saved_x = 0;
        if (win->saved_y < 35) win->saved_y = 35;
        return;
    }

    if (win->w > max_w) win->w = max_w;
    if (win->h > max_h) win->h = max_h;
    if (win->x + win->w > (int)SCREEN_W) win->x = (int)SCREEN_W - win->w;
    if (win->y + win->h > (int)SCREEN_H) win->y = (int)SCREEN_H - win->h;
    if (win->x < 0) win->x = 0;
    if (win->y < 35) win->y = 35;
}

static int desktop_refresh_display(void)
{
    struct fb_info updated;
    if (sys_get_fb_info(&updated) != 0 ||
        updated.width < 800 || updated.height < 600 ||
        updated.width > MAX_FB_WIDTH || updated.height > MAX_FB_HEIGHT ||
        updated.pitch < updated.width * 4u || updated.bpp != 32)
        return -1;

    if (updated.width == fb_info.width && updated.height == fb_info.height &&
        updated.pitch == fb_info.pitch)
        return 0;

    fb_info = updated;
    clip_x = 0;
    clip_y = 0;
    clip_w = (int)fb_info.width;
    clip_h = (int)fb_info.height;
    for (window_t *win = win_head; win; win = win->next)
        desktop_clamp_window(win);

    if (cursor_x >= (int)SCREEN_W) cursor_x = (int)SCREEN_W - 1;
    if (cursor_y >= (int)SCREEN_H) cursor_y = (int)SCREEN_H - 1;
    old_cursor_x = cursor_x;
    old_cursor_y = cursor_y;
    mark_all_dirty();
    return 1;
}

static void set_clip(int x, int y, int w, int h) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > (int)fb_info.width) w = fb_info.width - x;
    if (y + h > (int)fb_info.height) h = fb_info.height - y;
    if (w < 0) w = 0;
    if (h < 0) h = 0;
    clip_x = x; clip_y = y; clip_w = w; clip_h = h;
}

static void draw_rect(int dx, int dy, int w, int h, uint32_t color) {
    if (w <= 0 || h <= 0) return;
    int cx1 = clip_x > dx ? clip_x : dx;
    int cy1 = clip_y > dy ? clip_y : dy;
    int cx2 = (clip_x + clip_w) < (dx + w) ? (clip_x + clip_w) : (dx + w);
    int cy2 = (clip_y + clip_h) < (dy + h) ? (clip_y + clip_h) : (dy + h);
    for (int y = cy1; y < cy2; y++)
        for (int x = cx1; x < cx2; x++)
            fb_back[y * fb_info.width + x] = color;
}

static void draw_rounded_rect_alpha(int dx, int dy, int w, int h, int radius, uint32_t color, uint8_t a) {
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            if (x < radius && y < radius) {
                if ((radius - x) * (radius - x) + (radius - y) * (radius - y) > radius * radius) continue;
            }
            if (x >= w - radius && y < radius) {
                if ((x - (w - radius - 1)) * (x - (w - radius - 1)) + (radius - y) * (radius - y) > radius * radius) continue;
            }
            if (x < radius && y >= h - radius) {
                if ((radius - x) * (radius - x) + (y - (h - radius - 1)) * (y - (h - radius - 1)) > radius * radius) continue;
            }
            if (x >= w - radius && y >= h - radius) {
                if ((x - (w - radius - 1)) * (x - (w - radius - 1)) + (y - (h - radius - 1)) * (y - (h - radius - 1)) > radius * radius) continue;
            }
            int px = dx + x;
            int py = dy + y;
            if (px >= 0 && px < (int)fb_info.width && py >= 0 && py < (int)fb_info.height) {
                uint32_t bg = fb_back[py * fb_info.width + px];
                uint8_t r = ((color >> 16) & 0xFF) * a / 255 + ((bg >> 16) & 0xFF) * (255 - a) / 255;
                uint8_t g = ((color >> 8) & 0xFF) * a / 255 + ((bg >> 8) & 0xFF) * (255 - a) / 255;
                uint8_t b = (color & 0xFF) * a / 255 + (bg & 0xFF) * (255 - a) / 255;
                fb_back[py * fb_info.width + px] = (r << 16) | (g << 8) | b;
            }
        }
    }
}

static void draw_rect_alpha(int dx, int dy, int w, int h, uint32_t color, uint8_t a) {
    if (w <= 0 || h <= 0) return;
    if (a == 255) { draw_rect(dx, dy, w, h, color); return; }
    if (a == 0) return;
    int cx1 = clip_x > dx ? clip_x : dx;
    int cy1 = clip_y > dy ? clip_y : dy;
    int cx2 = (clip_x + clip_w) < (dx + w) ? (clip_x + clip_w) : (dx + w);
    int cy2 = (clip_y + clip_h) < (dy + h) ? (clip_y + clip_h) : (dy + h);
    uint32_t a32 = a;
    uint32_t cr = (color >> 16) & 0xFF;
    uint32_t cg = (color >> 8) & 0xFF;
    uint32_t cb = color & 0xFF;
    for (int y = cy1; y < cy2; y++) {
        for (int x = cx1; x < cx2; x++) {
            uint32_t bg = fb_back[y * fb_info.width + x];
            uint32_t bg_r = (bg >> 16) & 0xFF, bg_g = (bg >> 8) & 0xFF, bg_b = bg & 0xFF;
            fb_back[y * fb_info.width + x] =
                (((cr * a32 + bg_r * (255 - a32)) / 255) << 16) |
                (((cg * a32 + bg_g * (255 - a32)) / 255) << 8) |
                ((cb * a32 + bg_b * (255 - a32)) / 255);
        }
    }
}

/* Blit a grayscale alpha-mask glyph (GLYPH_W*GLYPH_H bytes from statusglyphs.h),
 * tinted to `color`, alpha-blended over the background. One asset per icon serves
 * every honest state: pass a dim grey for "no driver / down", cyan for "live". */
static void draw_glyph_tinted(int dx, int dy, const unsigned char *mask, uint32_t color) {
    uint32_t cr = (color >> 16) & 0xFF, cg = (color >> 8) & 0xFF, cb = color & 0xFF;
    for (int gy = 0; gy < GLYPH_H; gy++) {
        int ry = dy + gy;
        if (ry < clip_y || ry >= clip_y + clip_h) continue;
        for (int gx = 0; gx < GLYPH_W; gx++) {
            int rx = dx + gx;
            if (rx < clip_x || rx >= clip_x + clip_w) continue;
            uint32_t a = mask[gy * GLYPH_W + gx];
            if (a == 0) continue;
            uint32_t bg = fb_back[ry * fb_info.width + rx];
            uint32_t br = (bg >> 16) & 0xFF, bgc = (bg >> 8) & 0xFF, bb = bg & 0xFF;
            fb_back[ry * fb_info.width + rx] =
                (((cr * a + br  * (255 - a)) / 255) << 16) |
                (((cg * a + bgc * (255 - a)) / 255) << 8) |
                 ((cb * a + bb  * (255 - a)) / 255);
        }
    }
}

static void draw_char(int dx, int dy, char c, uint32_t color) {
    if (c < 32 || c > 126) return;
    const uint8_t *g = &font_bitmap[(int)c][0][0];   /* 16*8 alpha-coverage bytes */
    uint32_t cr = (color >> 16) & 0xFF, cg = (color >> 8) & 0xFF, cb = color & 0xFF;
    for (int y = 0; y < 16; y++) {
        int ry = dy + y;
        if (ry < clip_y || ry >= clip_y + clip_h) continue;
        for (int x = 0; x < 8; x++) {
            int rx = dx + x;
            if (rx < clip_x || rx >= clip_x + clip_w) continue;
            uint32_t a = g[y * 8 + x];
            if (!a) continue;                            /* transparent: skip */
            if (a == 255) { fb_back[ry * fb_info.width + rx] = color; continue; }
            uint32_t bg = fb_back[ry * fb_info.width + rx];
            uint32_t br = (bg >> 16) & 0xFF, bgc = (bg >> 8) & 0xFF, bb = bg & 0xFF;
            uint32_t rr = (cr * a + br * (255 - a)) / 255;
            uint32_t rg = (cg * a + bgc * (255 - a)) / 255;
            uint32_t rb = (cb * a + bb * (255 - a)) / 255;
            fb_back[ry * fb_info.width + rx] = (rr << 16) | (rg << 8) | rb;  /* AA blend */
        }
    }
}
static void draw_string(int dx, int dy, const char *str, uint32_t color) {
    if (!str) return;
    while (*str) { draw_char(dx, dy, *str++, color); dx += 8; }
}
static void draw_bitmap(int dx, int dy, int w, int h, const uint8_t *src) {
    if (w <= 0 || h <= 0 || !src) return;
    int cx1 = clip_x > dx ? clip_x : dx;
    int cy1 = clip_y > dy ? clip_y : dy;
    int cx2 = (clip_x + clip_w) < (dx + w) ? (clip_x + clip_w) : (dx + w);
    int cy2 = (clip_y + clip_h) < (dy + h) ? (clip_y + clip_h) : (dy + h);
    for (int y = cy1; y < cy2; y++) {
        for (int x = cx1; x < cx2; x++) {
            int sx = x - dx, sy = y - dy;
            int s_idx = (sy * w + sx) * 4;
            /* Baked image assets (assets.h arrays + splash.bgra) are stored
             * RGBA byte order (byte0=R). The framebuffer word is XRGB
             * (0x00RRGGBB), which is why solid draw_rect colors are correct but
             * images looked channel-swapped (blue<->gold) when read as BGRA. */
            uint32_t r = src[s_idx], g = src[s_idx+1], b = src[s_idx+2], a = src[s_idx+3];
            if (a == 0) continue;
            if (a == 255) {
                fb_back[y * fb_info.width + x] = (r << 16) | (g << 8) | b;
            } else {
                uint32_t bg = fb_back[y * fb_info.width + x];
                uint32_t bg_r = (bg >> 16) & 0xFF, bg_g = (bg >> 8) & 0xFF, bg_b = bg & 0xFF;
                fb_back[y * fb_info.width + x] =
                    (((r * a + bg_r * (255 - a)) / 255) << 16) |
                    (((g * a + bg_g * (255 - a)) / 255) << 8) |
                    ((b * a + bg_b * (255 - a)) / 255);
            }
        }
    }
}
/* Nearest-neighbour scaled blit: maps a srcw x srch RGBA image onto the
 * dstw x dsth destination rect. Used to stretch the fixed-size wallpaper across
 * whatever real framebuffer resolution Limine/VBox actually gave us (1024x768,
 * 1280x720, ...) so the desktop always fills the screen with no unpainted
 * border and stays centered. Respects the active clip like draw_bitmap, so the
 * dirty-rect redraw only touches the pixels it must.
 * ponytail: nearest-neighbour, not bilinear — a flat 2D wallpaper tolerates it;
 * add bilinear only if upscaling ever looks blocky. */
static void draw_bitmap_scaled(int dx, int dy, int dstw, int dsth,
                               int srcw, int srch, const uint8_t *src) {
    if (dstw <= 0 || dsth <= 0 || srcw <= 0 || srch <= 0 || !src) return;
    int cx1 = clip_x > dx ? clip_x : dx;
    int cy1 = clip_y > dy ? clip_y : dy;
    int cx2 = (clip_x + clip_w) < (dx + dstw) ? (clip_x + clip_w) : (dx + dstw);
    int cy2 = (clip_y + clip_h) < (dy + dsth) ? (clip_y + clip_h) : (dy + dsth);
    for (int y = cy1; y < cy2; y++) {
        int sy = ((y - dy) * srch) / dsth;
        if (sy >= srch) sy = srch - 1;
        for (int x = cx1; x < cx2; x++) {
            int sx = ((x - dx) * srcw) / dstw;
            if (sx >= srcw) sx = srcw - 1;
            int s_idx = (sy * srcw + sx) * 4;
            uint32_t r = src[s_idx], g = src[s_idx+1], b = src[s_idx+2], a = src[s_idx+3];
            if (a == 0) continue;
            if (a == 255) {
                fb_back[y * fb_info.width + x] = (r << 16) | (g << 8) | b;
            } else {
                uint32_t bg = fb_back[y * fb_info.width + x];
                uint32_t bg_r = (bg >> 16) & 0xFF, bg_g = (bg >> 8) & 0xFF, bg_b = bg & 0xFF;
                fb_back[y * fb_info.width + x] =
                    (((r * a + bg_r * (255 - a)) / 255) << 16) |
                    (((g * a + bg_g * (255 - a)) / 255) << 8) |
                    ((b * a + bg_b * (255 - a)) / 255);
            }
        }
    }
}
static void draw_border(int dx, int dy, int w, int h, uint32_t color) {
    draw_rect(dx, dy, w, 1, color); draw_rect(dx, dy+h-1, w, 1, color);
    draw_rect(dx, dy, 1, h, color); draw_rect(dx+w-1, dy, 1, h, color);
}

static void u_itoa(uint64_t v, char *out) {
    int n = 0;
    if (v == 0) out[n++] = '0';
    while (v > 0) { out[n++] = '0' + (v % 10); v /= 10; }
    out[n] = 0;
    for (int j = 0; j < n/2; j++) { char t = out[j]; out[j] = out[n-1-j]; out[n-1-j] = t; }
}

/* Bounded string copy into a fixed buffer (caller passes a generous dest). */
static void u_strcpy(char *dst, const char *src) {
    int i = 0; while (src[i]) { dst[i] = src[i]; i++; } dst[i] = 0;
}

/* ================================================================
 *  Window management
 * ================================================================ */
static void bring_to_front(window_t *win) {
    if (win == win_tail) return;
    if (win_head == win) win_head = win->next;
    else {
        window_t *curr = win_head;
        while (curr && curr->next != win) curr = curr->next;
        if (curr) curr->next = win->next;
    }
    if (win_tail) win_tail->next = win;
    win->next = 0; win_tail = win;
    mark_window_dirty(win);
}

window_t *create_window(int x, int y, int w, int h, const char *title,
    void (*draw_cb)(window_t*, uint32_t*, int),
    void (*kbd_cb)(window_t*, char),
    void (*click_cb)(window_t*, int, int))
{
    if (num_windows >= MAX_WINDOWS) return 0;
    window_t *win = &windows[num_windows++];
    win->id = num_windows; win->x = x; win->y = y; win->w = w; win->h = h;
    for (int i = 0; i < 63 && title[i]; i++) win->title[i] = title[i];
    win->title[63] = 0;
    win->is_visible = 0; win->is_focused = 0;
    win->is_minimized = 0; win->is_maximized = 0; win->app_chrome = 1;
    win->saved_x = x; win->saved_y = y; win->saved_w = w; win->saved_h = h;
    win->draw_cb = draw_cb; win->kbd_cb = kbd_cb; win->click_cb = click_cb;
    win->text_len = 0; win->text_buf[0] = 0; win->scroll_offset = 0;
    if (!win_head) win_head = win_tail = win;
    else { win_tail->next = win; win_tail = win; }
    return win;
}

/* Draw a circle (filled) at (cx, cy) with radius r */
static void draw_circle(int cx, int cy, int r, uint32_t color) {
    for (int dy = -r; dy <= r; dy++) {
        for (int dx = -r; dx <= r; dx++) {
            if (dx*dx + dy*dy <= r*r) {
                int px = cx + dx, py = cy + dy;
                if (px >= clip_x && px < clip_x + clip_w && py >= clip_y && py < clip_y + clip_h)
                    fb_back[py * fb_info.width + px] = color;
            }
        }
    }
}

static void draw_window_frame(window_t *win) {
    if (!win->is_visible) return;
    /* Window body */
    draw_rect_alpha(win->x, win->y, win->w, win->h, 0x050A15, theme_alpha);
    draw_border(win->x, win->y, win->w, win->h, win->is_focused ? 0x00FFCC : 0x555555);
    /* Title bar */
    draw_rect(win->x, win->y, win->w, 28, win->is_focused ? 0x0A2233 : 0x222222);
    /* Title text (left margin; no macOS traffic-light dots) */
    draw_string(win->x + 12, win->y + 7, win->title, 0x00FFCC);
    /* Simple Windows-style controls on the RIGHT -- apps only. Launchers/panels
     * (app_chrome==0, e.g. Quick Access) show none. */
    if (win->app_chrome) {
        int cy = win->y + 14;
        uint32_t ic = win->is_focused ? 0xDCE6F0 : 0x8A94A0;
        int cxc = win->x + win->w - 16;   /* close    (X)      */
        int cxm = win->x + win->w - 38;   /* maximise (square) */
        int cxn = win->x + win->w - 60;   /* minimise (dash)   */
        draw_rect(cxn - 5, cy + 3, 10, 2, ic);
        draw_border(cxm - 5, cy - 5, 10, 10, ic);
        for (int k = 0; k < 9; k++) {
            draw_rect(cxc - 4 + k, cy - 4 + k, 1, 1, ic);   /* X: top-left -> bottom-right */
            draw_rect(cxc - 4 + k, cy + 4 - k, 1, 1, ic);   /* X: bottom-left -> top-right */
        }
    }
    /* Resize grip: three diagonal ticks in the bottom-right corner (only when
     * not maximized, matching the resize hit-test in the event loop). */
    if (!win->is_maximized) {
        uint32_t g = win->is_focused ? 0x00FFCC : 0x556677;
        int gx = win->x + win->w - 4, gy = win->y + win->h - 4;
        draw_rect(gx - 6, gy, 6, 1, g);
        draw_rect(gx - 3, gy - 3, 3, 1, g);
        draw_rect(gx, gy - 6, 1, 6, g);
        draw_rect(gx - 3, gy, 1, 3, g);
    }
}

/* Toggle maximize: if maximized, restore; else maximize */
static void toggle_maximize(window_t *win) {
    if (win->is_maximized) {
        win->x = win->saved_x; win->y = win->saved_y;
        win->w = win->saved_w; win->h = win->saved_h;
        win->is_maximized = 0;
    } else {
        win->saved_x = win->x; win->saved_y = win->y;
        win->saved_w = win->w; win->saved_h = win->h;
        /* Maximize to workspace area (avoid panels) */
        win->x = 180; win->y = 38;
        win->w = SCREEN_W - 360; win->h = SCREEN_H - 128;
        win->is_maximized = 1;
    }
    mark_all_dirty();
}

/* Cycle focus to next visible window (for Alt+Tab) */
static void cycle_window_focus(void) {
    if (!win_head) return;
    /* Find current focused window */
    window_t *focused = 0;
    window_t *curr = win_head;
    while (curr) {
        if (curr->is_focused && curr->is_visible) focused = curr;
        curr = curr->next;
    }
    /* Find next visible window after focused */
    window_t *next = 0;
    if (focused) {
        next = focused->next;
        while (next && (!next->is_visible || next->is_minimized)) next = next->next;
    }
    if (!next) {
        /* Wrap around */
        next = win_head;
        while (next && (!next->is_visible || next->is_minimized)) next = next->next;
    }
    if (next && next != focused) {
        if (focused) { focused->is_focused = 0; mark_window_dirty(focused); }
        next->is_focused = 1;
        bring_to_front(next);
        mark_window_dirty(next);
    }
}

/* ---- str_contains: case-insensitive substring search ---- */
static int str_contains(const char *str, const char *sub) {
    int i = 0;
    while (str[i]) {
        int j = 0;
        while (str[i + j] && sub[j]) {
            char a = str[i+j], b = sub[j];
            if (a >= 'A' && a <= 'Z') a += 32;
            if (b >= 'A' && b <= 'Z') b += 32;
            if (a != b) break;
            j++;
        }
        if (!sub[j]) return 1;
        i++;
    }
    return 0;
}

/* Process stat cache (used by System Monitor, Capabilities, Code Studio, AI) */
static struct proc_stat_rec ps_cache[10];
static int ps_cache_count = 0;
static int ps_cache_stale = 1;

/* Real desktop-activity meter for the telemetry graph. cpu_ring is a shift
 * register of recent activity level, [0]=oldest .. [N-1]=newest.
 *
 * WHY activity and not a CPU %-of-cycle: an honest load % needs a real idle
 * thread to attribute halted time against, but smp_init() is disabled on this
 * single-CPU build (kernel_main.c) so cpu->idle is NULL and the busy/total tick
 * ratio (syscall 47) is degenerate — it reads a flat 100% because the CPU never
 * halts (INIT busy-polls; sys_yield returns immediately). Rather than dress a
 * meaningless constant up as "load", we graph a signal we CAN measure honestly:
 * real input/compositor events processed per ~250ms (ui_events is incremented
 * once per real mouse/keyboard event in the main loop). It moves when the
 * desktop is actually used, flat when idle — a real reading, never fabricated.
 * ponytail: a true %-of-cycle CPU meter is deferred with the idle-thread/
 * blocking-yield work the syscall.h SYS_YIELD note flags as hazardous. */
#define CPU_GRAPH_N 56
static uint8_t  cpu_ring[CPU_GRAPH_N];
static int      cpu_ring_fill = 0;
static int      cpu_pct = 0;                 /* latest activity level 0..100 */
static uint64_t act_last_events = 0, act_last_ms = 0;
static void cpu_sample(void) {
    uint64_t now = sys_uptime_ms();
    if (act_last_ms && now - act_last_ms < 250) return;   /* ~4 Hz sampling */
    uint64_t de = ui_events - act_last_events;
    int p = (int)(de * 4); if (p > 100) p = 100;          /* ~25 events saturates */
    cpu_pct = p;
    for (int i = 0; i < CPU_GRAPH_N - 1; i++) cpu_ring[i] = cpu_ring[i + 1];
    cpu_ring[CPU_GRAPH_N - 1] = (uint8_t)p;
    if (cpu_ring_fill < CPU_GRAPH_N) cpu_ring_fill++;
    act_last_events = ui_events; act_last_ms = now;
}

/* ================================================================
 *  TERMINAL
 * ================================================================ */
static char term_lines[24][80];
static int term_num_lines = 0;

/* Stage 3: a sutra-shell line that is neither a builtin nor a runnable binary is
 * NOT a dead end — it is sent to the real AI service over the SAME AST/IPC pipe the
 * SUTRA AI panel uses (ai_send_prompt), and the streamed reply is routed back into
 * this terminal by request-seq match in ai_drain_replies(). No AST theater: the
 * shell stays deterministic for real commands; only genuine free text falls through. */
static int      ai_send_prompt(const char *prompt);  /* defined with the AI panel below */
static uint32_t ai_req_seq;                           /* request seq (defined below)     */
static int      term_ai_pending = 0;
static uint32_t term_ai_seq = 0;
/* Set only after INIT successfully spawns the real guest AI service.  This is
 * a process-start signal, not a claim that a production model is loaded; the
 * first request still reports the service's honest model/error result. */
static int      ai_service_started = 0;

static void term_push_line(const char *msg, int len) {
    if (len < 0) len = 0;
    if (len > 79) len = 79;
    if (term_num_lines >= 24) {
        for (int j = 1; j < 24; j++)
            for (int i = 0; i < 80; i++) term_lines[j-1][i] = term_lines[j][i];
        term_num_lines = 23;
    }
    for (int i = 0; i < len; i++) term_lines[term_num_lines][i] = msg[i];
    term_lines[term_num_lines][len] = 0;
    term_num_lines++;
}

/* AI result chunks may contain real source newlines. Keep those visible and
 * wrap long status/code lines instead of drawing a newline byte as an invisible
 * glyph or silently losing everything after column 79. */
static void term_print(const char *msg) {
    int off = 0;
    if (!msg || !msg[0]) { term_push_line("", 0); return; }
    for (;;) {
        char line[80];
        int n = 0;
        while (msg[off] && msg[off] != '\n' && n < 79) line[n++] = msg[off++];
        term_push_line(line, n);
        if (msg[off] == '\n') {
            off++;
            if (!msg[off]) break;
            continue;
        }
        if (!msg[off]) break;
        /* The current physical line filled; continue with the remaining text. */
    }
}
/* ================================================================
 *  HTTP FETCH (native-language, shared by both terminals)
 * ================================================================
 * Surface-first web fetch over the SAME proven ring-3 path net_test.elf proved
 * (kernel DNS -> TCP :80 -> GET -> recv real bytes). A URL in a natural-language
 * line IS the fetch intent -- no `fetch` command verb, so both terminals stay
 * native-language. Both http:// and https:// use the real network paths below;
 * search without a URL is not implemented and is never presented as a web result.
 *
 * ponytail: synchronous -- the loop yield()s (pumping net_socket_poll) and blocks
 * the compositor for the fetch (~1s to a live host, bounded by FETCH_SPIN so a
 * dead host can't hang the desktop). Upgrade: async fetch driven from the event
 * loop. And when the agentic tool-loop lands, fetch becomes a real net.fetch
 * service tool the MODEL emits; this URL trigger is the surface-first stand-in.
 */
static void ai_print(const char *msg);   /* defined with the AI terminal below */
static void draw_ai_link_badge(int x, int y, int working);

#define FETCH_SPIN 2000000
#define FETCH_DRAIN_SPIN 5000
#define FETCH_ERR_TLS   (-100)   /* https:// -> route through the TLS fetch path */
#define FETCH_ERR_URL   (-101)   /* no host could be parsed                */
#define FETCH_ERR_DNS   (-102)   /* name did not resolve                   */
#define FETCH_ERR_CONN  (-103)   /* socket/connect failed                  */
#define FETCH_ERR_SEND  (-104)   /* send failed                            */
#define FETCH_ERR_RECV  (-105)   /* recv failed / timed out                */

/* A token is a bare host if it has a dot and ends in a known TLD -- keeps
 * "example.com"/"brave.com" while rejecting "file.txt". */
static int fetch_is_tld(const char *t, int dot, int end) {
    const char *tlds[] = {"com","org","net","io","dev","ai","co","gov","edu"};
    int n = end - dot - 1;
    for (unsigned k = 0; k < sizeof(tlds)/sizeof(tlds[0]); k++) {
        const char *e = tlds[k]; int m = 0; while (e[m]) m++;
        if (m != n) continue;
        int ok = 1;
        for (int i = 0; i < n; i++) { char a = t[dot+1+i]; if (a>='A'&&a<='Z') a+=32; if (a != e[i]) { ok = 0; break; } }
        if (ok) return 1;
    }
    return 0;
}
/* Pull a URL out of a natural-language line. Fills host[] and path[] (path
 * defaults to "/"). Returns 1 = plain-http fetchable, FETCH_ERR_TLS = https
 * (host filled, for the message), 0 = no URL in the text. */
static int fetch_parse(const char *in, char *host, int host_cap, char *path, int path_cap) {
    int https = 0; const char *p = 0;
    for (const char *s = in; *s; s++) {                 /* explicit scheme wins */
        if (s[0]=='h'&&s[1]=='t'&&s[2]=='t'&&s[3]=='p') {
            if (s[4]=='s'&&s[5]==':'&&s[6]=='/'&&s[7]=='/') { https=1; p=s+8; break; }
            if (s[4]==':'&&s[5]=='/'&&s[6]=='/') { p=s+7; break; }
        }
    }
    if (!p) {                                            /* bare dotted host? */
        const char *s = in;
        while (*s) {
            while (*s==' '||*s=='\t') s++;
            if (!*s) break;
            const char *tok = s; int len = 0;
            while (tok[len] && tok[len]!=' ' && tok[len]!='\t') len++;
            /* The host ends at '/', but the cursor must advance past the whole
             * token: stopping the scan at '/' parked s on that slash forever
             * for paths like "/HOME/Desktop/HELLO.PY" (an infinite loop). */
            int hlen = 0, lastdot = -1;
            while (hlen < len && tok[hlen] != '/') {
                if (tok[hlen] == '.') lastdot = hlen;
                hlen++;
            }
            if (lastdot > 0 && fetch_is_tld(tok, lastdot, hlen)) { p = tok; break; }
            s = tok + len;
        }
        if (!p) return 0;
    }
    int h = 0;
    while (*p && *p!='/' && *p!=' ' && *p!='\t' && h < host_cap-1) host[h++] = *p++;
    host[h] = 0;
    if (h == 0) return FETCH_ERR_URL;
    int pp = 0;
    if (*p == '/') { while (*p && *p!=' ' && *p!='\t' && pp < path_cap-1) path[pp++] = *p++; }
    if (pp == 0 && path_cap > 1) path[pp++] = '/';
    path[pp] = 0;
    return https ? FETCH_ERR_TLS : 1;
}
/* Real GET. Fills out[] with the raw server bytes (headers + first body chunk),
 * NUL-terminated; returns byte count or a FETCH_ERR_*. Mirrors net_test.c. */
static int http_fetch(const char *host, const char *path, char *out, int out_cap) {
    uint32_t ip; long spin = FETCH_SPIN;
    for (;;) { int r = sys_dns_resolve(host, &ip); if (r==1) break; if (r<0||--spin<=0) return FETCH_ERR_DNS; sys_yield(); }
    int fd = sys_socket(); if (fd < 0) return FETCH_ERR_CONN;
    spin = FETCH_SPIN;
    for (;;) { int r = sys_connect(fd, ip, 80); if (r==1) break; if (r<0||--spin<=0) { sys_socket_close(fd); return FETCH_ERR_CONN; } sys_yield(); }
    char req[512]; int n = 0;
    const char *g = "GET "; while (*g) req[n++]=*g++;
    for (const char *c=path; *c && n<300; c++) req[n++]=*c;
    const char *h1 = " HTTP/1.1\r\nHost: "; for (const char *c=h1; *c; c++) req[n++]=*c;
    for (const char *c=host; *c && n<480; c++) req[n++]=*c;
    const char *h2 = "\r\nConnection: close\r\n\r\n"; for (const char *c=h2; *c; c++) req[n++]=*c;
    int sent = 0; spin = FETCH_SPIN;
    while (sent < n) { int r = sys_send(fd, req+sent, n-sent); if (r>0){sent+=r;continue;} if (r<0||--spin<=0){sys_socket_close(fd);return FETCH_ERR_SEND;} sys_yield(); }
    int total = 0, empties = 0; spin = FETCH_SPIN;
    while (total < out_cap-1) {
        int r = sys_recv(fd, out+total, out_cap-1-total);
        if (r>0) { total+=r; empties=0; continue; }
        if (r<0) break;                                  /* closed */
        if (total>0 && ++empties>FETCH_DRAIN_SPIN) break; /* stop waiting after a brief idle drain */
        if (--spin<=0) { if (total>0) break; sys_socket_close(fd); return FETCH_ERR_RECV; }
        sys_yield();
    }
    out[total] = 0; sys_socket_close(fd);
    return total;
}

/* Shared surface for both terminals: parse a URL out of `input`; if there is one,
 * do the real fetch and print the outcome through `sink` (term_print/ai_print).
 * Returns 1 if `input` was handled as a fetch, 0 if it held no URL (caller falls
 * back to its normal path). Honest per-case: https/errors are labelled, never faked. */
/* Print fetched bytes, line by line, bounded to what fits the small window. */
static void fetch_print_body(const char *body, int rc, void (*sink)(const char *)) {
    int printed = 0; char ln[80]; int c2 = 0;
    for (int i = 0; i < rc && printed < 16; i++) {
        char ch = body[i];
        if (ch=='\r') continue;
        if (ch=='\n' || c2>=78) { ln[c2]=0; sink(ln); c2=0; printed++; if (ch!='\n') { ln[c2++]=ch; } }
        else if (ch>=32 && ch<=126) ln[c2++]=ch;
    }
    if (c2>0 && printed<16) { ln[c2]=0; sink(ln); }
}

static int fetch_handle(const char *input, void (*sink)(const char *)) {
    char host[128], path[160];
    int pr = fetch_parse(input, host, sizeof(host), path, sizeof(path));
    if (pr == 0) return 0;                               /* no URL -> not a fetch */
    if (pr == FETCH_ERR_TLS) {                           /* https:// -> real TLS 1.3 */
        char line[96]; int li=0; const char *pre="   fetching https://";
        while (*pre) line[li++]=*pre++;
        for (const char *c=host; *c && li<90; c++) line[li++]=*c;
        line[li]=0; sink(line);
        static char tbody[2048];
        int rc = tls_fetch(host, path, tbody, sizeof(tbody));
        if (rc == TLS_ERR_DNS)   { sink("   https: DNS did not resolve (no network?)"); return 1; }
        if (rc == TLS_ERR_CONN)  { sink("   https: could not connect :443"); return 1; }
        if (rc == TLS_ERR_ALERT) { sink("   https: server sent a fatal alert"); return 1; }
        if (rc == TLS_ERR_FIN)   { sink("   https: server Finished mismatch (bad key schedule)"); return 1; }
        if (rc == TLS_ERR_CERT)  { sink("   https: certificate NOT trusted -- chain/hostname/date/signature rejected (fail-closed)"); return 1; }
        if (rc == TLS_ERR_PROTO) { sink("   https: TLS protocol error"); return 1; }
        if (rc < 0)              { sink("   https: TLS handshake failed"); return 1; }
        sink("   [TLS 1.3 -- certificate verified: chain -> pinned root, hostname + validity OK]");
        fetch_print_body(tbody, rc, sink);
        return 1;
    }
    if (pr == FETCH_ERR_URL) { sink("   fetch: could not parse a host"); return 1; }
    char line[96]; int li = 0;
    const char *pre = "   fetching http://"; while (*pre) line[li++]=*pre++;
    for (const char *c=host; *c && li<90; c++) line[li++]=*c;
    line[li]=0; sink(line);
    static char body[2048];
    int rc = http_fetch(host, path, body, sizeof(body));
    if (rc == FETCH_ERR_DNS)  { sink("   fetch: DNS did not resolve (no network?)"); return 1; }
    if (rc == FETCH_ERR_CONN) { sink("   fetch: could not connect :80"); return 1; }
    if (rc == FETCH_ERR_SEND) { sink("   fetch: send failed"); return 1; }
    if (rc == FETCH_ERR_RECV) { sink("   fetch: no response (timed out)"); return 1; }
    if (rc <= 0)              { sink("   fetch: empty response"); return 1; }
    fetch_print_body(body, rc, sink);
    return 1;
}


/* ---- natural-language file view -------------------------------------------
 * A clear read request naming a file ("show me HELLO.PY", "what is in
 * /HOME/Desktop/WELCOME.TXT") is served straight from the VFS with the same
 * output framing as cat. This is the natural-language surface for reading a
 * file; ordinary prose still falls through to ai_send_prompt() untouched. */
static void term_print_file_lines(const char *fbuf, int len) {
    if (len == 0) {
        term_print("   (empty file)");
        return;
    }
    char line[80] = "   "; int li = 3;
    for (int fi = 0; fi < len && fi < 200; fi++) {
        if (fbuf[fi] == '\n') {
            line[li] = 0; term_print(line);
            li = 0; line[li++] = ' '; line[li++] = ' '; line[li++] = ' ';
        } else if (li < 75) {
            line[li++] = fbuf[fi];
        }
    }
    if (li > 3) { line[li] = 0; term_print(line); }
}

static int nl_read_handle(const char *input) {
    char token[160];
    if (!nl_read_parse(input, token, (int)sizeof(token))) return 0;
    /* A URL in the line ("show example.com") belongs to fetch_handle, not us. */
    char host[128], fpath[160];
    if (fetch_parse(input, host, (int)sizeof(host),
                    fpath, (int)sizeof(fpath)) != 0) return 0;

    char fbuf[256];
    char cand[192];
    for (int i = 0; i < NL_READ_MAX_PATHS; i++) {
        if (!nl_read_candidate(token, i, cand, (int)sizeof(cand))) break;
        int64_t ret = tool_read_file(cand, fbuf, sizeof(fbuf) - 1);
        if (ret >= 0) {
            fbuf[ret] = 0;
            term_print_file_lines(fbuf, (int)ret);
            return 1;
        }
    }
    char msg[128] = "   file not found: ";
    int m = 19;
    for (int i = 0; token[i] && m < 120; i++) msg[m++] = token[i];
    msg[m] = 0;
    term_print(msg);
    return 1;
}

static void terminal_draw(window_t *win, uint32_t *buf, int pitch) {
    (void)buf; (void)pitch;
    draw_window_frame(win);
    draw_ai_link_badge(win->x + 176, win->y + 7, term_ai_pending);
    /* Terminal prompt header */
    draw_string(win->x + 10, win->y + 32, "$", 0x00FF88);
    int y = win->y + 35;
    int maxchars = (win->w - 20) / 8;
    if (maxchars < 8) maxchars = 8;
    if (maxchars > 79) maxchars = 79;
    int max_visible = (win->h - 75) / 15;
    if (max_visible < 1) max_visible = 1;
    int total_rows = 0;
    for (int i = 0; i < term_num_lines; i++) {
        int len = 0;
        while (term_lines[i][len]) len++;
        total_rows += len > 0 ? (len + maxchars - 1) / maxchars : 1;
    }
    int skip_rows = total_rows > max_visible ? total_rows - max_visible : 0;
    int drawn_rows = 0;
    for (int i = 0; i < term_num_lines && drawn_rows < max_visible; i++) {
        /* Color-code by line content */
        uint32_t color = 0xDDDDDD;
        if (term_lines[i][0] == '-' && term_lines[i][1] == '>') color = 0x00DDFF; /* AST translation = cyan */
        else if (term_lines[i][0] == ' ' && term_lines[i][3] == '-' && term_lines[i][4] == '>') color = 0x88BBDD; /* sub-arrow = light blue */
        else if (str_contains(term_lines[i], "[working]")) color = 0xFFCC44;
        else if (str_contains(term_lines[i], "[verified]")) color = 0x00FF88;
        else if (str_contains(term_lines[i], "[tool refused]")) color = 0xFFAA55;
        else if (term_lines[i][0] == '[' && str_contains(term_lines[i], "Validated")) color = 0x00FF88; /* validated = green */
        else if (str_contains(term_lines[i], "DETECTED")) color = 0xFFAA33; /* detection = orange */
        else if (str_contains(term_lines[i], "not found") || str_contains(term_lines[i], "failed")) color = 0xFF5555; /* error = red */
        else if (term_lines[i][0] == '>') color = 0xBBBBBB; /* user input echo = gray */
        int len = 0; while (term_lines[i][len]) len++;
        for (int off = 0; off == 0 || off < len; off += maxchars) {
            if (drawn_rows++ < skip_rows) continue;
            if (y + 15 > win->y + win->h - 40) break;
            char segment[80]; int n = 0;
            for (int j = off; j < len && n < maxchars && n < 79; j++)
                segment[n++] = term_lines[i][j];
            segment[n] = 0;
            draw_string(win->x + 10, y, segment, color);
            y += 15;
            if (drawn_rows - skip_rows >= max_visible) break;
        }
    }
    /* Input line */
    draw_string(win->x + 10, y + 5, "$ ", 0x00FFFF);
    draw_string(win->x + 26, y + 5, win->text_buf, 0xFFFFFF);
    if (win->is_focused) draw_rect(win->x + 26 + win->text_len * 8, y + 5, 8, 16, 0x00FF00);
}
static void ai_wait_begin(void);

static void terminal_kbd(window_t *win, char c) {
    if (c == 8 && win->text_len > 0) { win->text_len--; win->text_buf[win->text_len] = 0; mark_window_dirty(win); }
    else if (c >= 32 && c <= 126 && win->text_len < 79) { win->text_buf[win->text_len++] = c; win->text_buf[win->text_len] = 0; mark_window_dirty(win); }
    else if (c == '\n' || c == '\r') {
        if (win->text_len > 0) {
            char p[100]; int k = 0;
            p[k++] = '>'; p[k++] = ' ';
            for (int i = 0; i < win->text_len; i++) p[k++] = win->text_buf[i];
            p[k] = 0;
            term_print(p);

            char *input = win->text_buf;

            if (nl_read_handle(input)) {
                /* Natural-language file view handled deterministically. */
            } else if (str_contains(input, "help")) {
                term_print("Built-in: ls, cat <f>, run <f>, status, clear | show <file>");
            } else if (str_contains(input, "clear")) {
                term_num_lines = 0;
            } else if (str_contains(input, "status")) {
                uint64_t ss[2]; sys_sys_stat(ss);
                char mb[16]; u_itoa(ss[0] / (1024*1024), mb);
                char msg[80] = "   RAM: ";
                int m = 8, mi = 0; while(mb[mi]) msg[m++] = mb[mi++];
                msg[m++] = 'M'; msg[m++] = 'B'; msg[m] = 0;
                term_print(msg);
                struct rtc_time rt; sys_rtc_read(&rt);
                char tm[40] = "   Clock: ";
                m = 10;
                tm[m++] = '0' + (rt.hour / 10); tm[m++] = '0' + (rt.hour % 10);
                tm[m++] = ':';
                tm[m++] = '0' + (rt.minute / 10); tm[m++] = '0' + (rt.minute % 10);
                tm[m++] = ':';
                tm[m++] = '0' + (rt.second / 10); tm[m++] = '0' + (rt.second % 10);
                tm[m] = 0;
                term_print(tm);
            } else if (str_contains(input, "ls") || str_contains(input, "dir")) {
                char buf[512]; int64_t ret = sys_dir_list("/", buf, sizeof(buf));
                if (ret > 0) {
                    int pos = 0;
                    while (pos < ret) {
                        if (buf[pos] == 0) { pos++; continue; }
                        char line[80] = "   "; int li = 3;
                        while (pos < ret && buf[pos] && li < 75) { line[li++] = buf[pos]; pos++; }
                        line[li] = 0;
                        term_print(line);
                        if (pos < ret && buf[pos] == 0) pos++;
                    }
                }
            } else if (str_contains(input, "cat ")) {
                char *path = input;
                while (*path && *path != ' ') path++;
                if (*path == ' ') path++;
                char fbuf[256]; int64_t ret = tool_read_file(path, fbuf, sizeof(fbuf) - 1);
                if (ret >= 0) {
                    fbuf[ret] = 0;
                    term_print_file_lines(fbuf, (int)ret);
                } else {
                    term_print("   file not found");
                }
            } else if (fetch_handle(input, term_print)) {
                /* A URL in the natural-language line -> real web fetch (handled). */
            } else {
                /* Deterministic shell: try to execute the typed name as a binary.
                 * This is the terminal's own authority (real user command), not an
                 * AI-derived action — no AST theater, just the real spawn + result. */
                int pid = tool_exec(win->text_buf);
                if (pid > 0) {
                    char msg[64] = "   Process started PID: ";
                    char pstr[16]; u_itoa(pid, pstr);
                    int m = 24, pi = 0; while (pstr[pi]) msg[m++] = pstr[pi++]; msg[m] = 0;
                    term_print(msg);
                } else if (term_ai_pending) {
                    term_print("   SUTRA AI: still working; wait for current reply");
                } else if (ai_send_prompt(win->text_buf)) {
                    /* Not a builtin, not a binary -> real free text. Send it to the
                     * AI service over the real pipe; ai_drain_replies() streams the
                     * reply back here by seq match. Honest: no faked answer, and if
                     * no model is provisioned the service replies MODEL_UNAVAILABLE. */
                    term_ai_pending = 1;
                    term_ai_seq = ai_req_seq;   /* ai_send_prompt pre-incremented it */
                    ai_wait_begin();
                    term_print("   -> asking SUTRA AI...");
                } else {
                    term_print("   binary not found (AI service unreachable)");
                }
            }
            win->text_len = 0; win->text_buf[0] = 0;
        }
        mark_window_dirty(win);
    }
}

/* ================================================================
 *  FILES
 * ================================================================ */
static char fm_files[32][260];   /* VFAT long name (<=255) + optional '/' + NUL. ponytail: 32*260≈8KB static */
static int fm_num_files = -1;
static char fm_path[128] = "/HOME";
static int fm_scroll = 0;   /* Files grid vertical scroll offset, pixels */
static int fm_sidebar_sel = 0; /* default: Home (a clean user folder, not raw root) */
static int fm_sel_index = -1;  /* selected fm_files[] row (-1 = none); drives the Delete button */

static const char *fm_sidebar_names[] = {
    "Home", "Desktop", "Downloads", "Documents", "Pictures", "Videos", "This PC"
};
/* Each sidebar name maps to a REAL FAT16 path (8.3, authored by make_fat_image.py
 * so the folder actually exists). Home/This PC are the root; the rest are genuine
 * directories the Files grid lists dynamically via sys_dir_list. */
static const char *fm_sidebar_paths[] = {
    "/HOME", "/HOME/Desktop", "/HOME/Downloads", "/HOME/Documents", "/HOME/Pictures", "/HOME/Videos", "/"
};
#define FM_SIDEBAR_COUNT 7
#define FM_PICTURES_IDX  4

/* Pictures is a type-aware "photos section", not one folder: when selected it
 * aggregates image files found across the standard folders + root, so a photo
 * added anywhere shows up here. Non-Pictures views list a single directory. */
static int fm_photos_view = 0;
static const char *fm_photo_dirs[] = {
    "/HOME", "/HOME/Desktop", "/HOME/Downloads", "/HOME/Documents", "/HOME/Pictures", "/HOME/Videos"
};
#define FM_PHOTO_DIRS 6

static char fm_up_ascii(char c) { return (c >= 'a' && c <= 'z') ? (char)(c - 32) : c; }

/* True if `name` ends in a known image extension (case-insensitive). Folder
 * entries (trailing '/') are never images. Drives the photo icon + the Pictures
 * aggregate. */
static int fm_is_image(const char *name) {
    int n = 0; while (name[n]) n++;
    if (n == 0 || name[n - 1] == '/') return 0;
    int dot = -1;
    for (int i = 0; i < n; i++) if (name[i] == '.') dot = i;
    if (dot < 0) return 0;
    const char *e = name + dot + 1;
    static const char *exts[] = { "PNG", "JPG", "JPEG", "BMP", "GIF", "BGRA", 0 };
    for (int k = 0; exts[k]; k++) {
        int i = 0;
        while (exts[k][i] && e[i] && fm_up_ascii(e[i]) == exts[k][i]) i++;
        if (exts[k][i] == 0 && e[i] == 0) return 1;
    }
    return 0;
}

/* A dir_list entry names a folder if it ends in '/' (SYS_DIR_LIST appends one —
 * see syscall.c dirlist_append). That trailing slash is the only folder/file
 * signal the Files app has, so it drives both the icon and the click. */
static int fm_is_dir(const char *name) {
    int n = 0;
    while (name[n]) n++;
    return n > 0 && name[n - 1] == '/';
}

/* Descend into `name` (a dir entry, e.g. "DOCS/"). fm_path is stored WITHOUT a
 * trailing slash (vfs_path_bounded rejects one except for bare root), so build
 * "/DOCS" from "/" and "/DOCS/NOTES" from "/DOCS". Bounded to fm_path's size. */
static void fm_enter(const char *name) {
    char next[128];
    int k = 0;
    /* copy current path (without its own trailing slash, already so) */
    for (; fm_path[k] && k < 126; k++) next[k] = fm_path[k];
    /* add a separator unless we are at bare root "/" */
    if (!(next[0] == '/' && k == 1)) { if (k < 126) next[k++] = '/'; }
    /* append the entry name, dropping its trailing '/' */
    for (int j = 0; name[j] && name[j] != '/' && k < 127; j++) next[k++] = name[j];
    next[k] = 0;
    for (int i = 0; i <= k; i++) fm_path[i] = next[i];
    fm_num_files = -1;
    fm_sel_index = -1;    /* selection does not carry across a folder change */
    fm_photos_view = 0;   /* navigating into a real folder leaves the photos view */
}

/* Go up one component: "/DOCS/NOTES" -> "/DOCS" -> "/". */
static void fm_up(void) {
    int last = -1, n = 0;
    while (fm_path[n]) { if (fm_path[n] == '/') last = n; n++; }
    if (last <= 0) { fm_path[0] = '/'; fm_path[1] = 0; }   /* back to root */
    else fm_path[last] = 0;
    fm_num_files = -1;
    fm_sel_index = -1;
    fm_photos_view = 0;
}

/* List `dir` via sys_dir_list and append entries to fm_files (bounded to 32). When
 * images_only, keep only image files (the Pictures aggregate). Returns nothing;
 * fm_num_files is the running total. */
static void fm_list_into(const char *dir, int images_only) {
    char buf[1024];
    int64_t ret = sys_dir_list(dir, buf, sizeof(buf));
    if (ret <= 0) return;
    if (ret > (int64_t)sizeof(buf)) ret = sizeof(buf);
    int pos = 0;
    while (pos < ret && fm_num_files < 32) {
        if (buf[pos] == 0) { pos++; continue; }
        char name[260]; int i = 0;
        while (pos < ret && buf[pos]) { if (i < 259) name[i++] = buf[pos]; pos++; }
        name[i] = 0;
        if (pos < ret && buf[pos] == 0) pos++;
        if (images_only && !fm_is_image(name)) continue;
        for (int k = 0; k <= 259; k++) { fm_files[fm_num_files][k] = name[k]; if (!name[k]) break; }
        fm_num_files++;
    }
}

static void fm_refresh(void) {
    fm_num_files = 0;
    fm_scroll = 0;              /* new listing -> back to the top */
    if (fm_photos_view) {
        for (int d = 0; d < FM_PHOTO_DIRS && fm_num_files < 32; d++)
            fm_list_into(fm_photo_dirs[d], 1);
        return;
    }
    fm_list_into(fm_path, 0);
}

/* Create a new folder in the current directory. No text-input dialog exists yet,
 * so pick the first free "NEW<n>" name (n=0..9) not already present, build the
 * absolute path from fm_path (stored without a trailing slash except bare root),
 * and issue SYS_MKDIR. On success force a refresh so the new folder appears; on
 * failure leave the view unchanged (the folder simply does not show up — honest,
 * no fake entry). Returns the syscall rc for the caller to log if it wants.
 * ponytail: fixed NEW0..NEW9 names, no rename UI; add an inline name editor when
 * the compositor grows a text-entry widget. */
static int64_t fm_new_folder(void) {
    if (fm_num_files == -1) fm_refresh();
    for (int n = 0; n <= 9; n++) {
        char leaf[5]; leaf[0]='N'; leaf[1]='E'; leaf[2]='W'; leaf[3]=(char)('0'+n); leaf[4]=0;
        /* skip if a same-named entry already exists in this dir */
        int taken = 0;
        for (int i = 0; i < fm_num_files; i++) {
            int j = 0;
            while (leaf[j] && fm_files[i][j] == leaf[j]) j++;
            /* fm_files dir entries carry a trailing '/'; match name then '/' or NUL */
            if (leaf[j] == 0 && (fm_files[i][j] == 0 || fm_files[i][j] == '/')) { taken = 1; break; }
        }
        if (taken) continue;

        char path[128];
        int k = 0;
        for (; fm_path[k] && k < 122; k++) path[k] = fm_path[k];
        if (!(path[0] == '/' && k == 1)) { if (k < 122) path[k++] = '/'; }
        for (int j = 0; leaf[j] && k < 127; j++) path[k++] = leaf[j];
        path[k] = 0;

        int64_t rc = sys_mkdir(path);
        if (rc == 0) { fm_num_files = -1; }   /* success: re-list to show it */
        return rc;
    }
    return -1;   /* all NEW0..NEW9 taken */
}

/* Create a real empty-ish file NEW<n>.TXT in the current folder, same subdir-aware
 * path build as fm_new_folder. Uses the proven O_CREAT|O_WRONLY create path (the
 * one fs.write drives) + a small real payload so the byte-count is non-zero. On
 * success re-lists so the file shows immediately.
 * ponytail: fixed NEW0..NEW9.TXT names + fixed seed text, no name/content editor;
 * add an inline editor when the compositor grows a text-entry widget. */
static int64_t fm_new_file(void) {
    if (fm_num_files == -1) fm_refresh();
    for (int n = 0; n <= 9; n++) {
        char leaf[9] = { 'N','E','W',(char)('0'+n),'.','T','X','T',0 };
        int taken = 0;
        for (int i = 0; i < fm_num_files; i++) {
            int j = 0;
            while (leaf[j] && fm_files[i][j] == leaf[j]) j++;
            if (leaf[j] == 0 && (fm_files[i][j] == 0 || fm_files[i][j] == '/')) { taken = 1; break; }
        }
        if (taken) continue;

        char path[128];
        int k = 0;
        for (; fm_path[k] && k < 118; k++) path[k] = fm_path[k];
        if (!(path[0] == '/' && k == 1)) { if (k < 118) path[k++] = '/'; }
        for (int j = 0; leaf[j] && k < 127; j++) path[k++] = leaf[j];
        path[k] = 0;

        int64_t fd = sys_file_open(path, 2u | 4u);   /* WRONLY|CREAT */
        if (fd < 0) return fd;
        const char *seed = "new file\n";
        int sn = 0; while (seed[sn]) sn++;
        sys_file_write((int)fd, seed, (uint32_t)sn);
        int64_t cl = sys_file_close((int)fd);        /* FAT16 commits on close */
        if (cl == 0) { fm_num_files = -1; }          /* success: re-list to show it */
        return cl;
    }
    return -1;   /* all NEW0..NEW9.TXT taken */
}

/* Move the currently-selected file/folder to the Recycle Bin (manual delete =
 * straight to Bin, no popup — reversible by design). Builds the absolute path
 * the same subdir-aware way fm_new_file does, drops any trailing '/', and calls
 * rb_delete (SYS_RENAME into /BIN + index line). On success re-lists and clears
 * the selection. Returns the rb_delete rc (0 on success) or -1 if nothing valid
 * is selected. */
static int fm_delete_selected(void) {
    if (fm_photos_view) return -1;                 /* aggregate view has no real dir */
    if (fm_sel_index < 0 || fm_sel_index >= fm_num_files) return -1;
    const char *name = fm_files[fm_sel_index];

    char path[128];
    int k = 0;
    for (; fm_path[k] && k < 118; k++) path[k] = fm_path[k];
    if (!(path[0] == '/' && k == 1)) { if (k < 118) path[k++] = '/'; }
    for (int j = 0; name[j] && name[j] != '/' && k < 127; j++) path[k++] = name[j];
    path[k] = 0;

    int rc = rb_delete(path);
    if (rc == 0) { fm_num_files = -1; fm_sel_index = -1; }
    return rc;
}

/* Window-relative top-left of the icon for grid slot `slot`, matching fm_draw's
 * exact wrap arithmetic so click hit-testing lines up with what's drawn. */
static void fm_cell(int slot, int win_w, int *rx, int *ry) {
    int x = 140, y = 65;
    for (int i = 0; i < slot; i++) {
        x += 65;
        if (x > win_w - 60) { x = 140; y += 70; }
    }
    *rx = x; *ry = y;
}
static void fm_draw(window_t *win, uint32_t *buf, int pitch) {
    (void)buf; (void)pitch;
    draw_window_frame(win);

    /* Sidebar */
    draw_rect_alpha(win->x + 1, win->y + 28, 120, win->h - 29, 0x0A1520, 240);
    for (int i = 0; i < FM_SIDEBAR_COUNT; i++) {
        uint32_t col = (i == fm_sidebar_sel) ? 0x00FFCC : 0xA0AAB5;
        if (i == fm_sidebar_sel) draw_rect_alpha(win->x + 2, win->y + 38 + i * 22, 118, 20, 0x152535, 200);
        draw_string(win->x + 10, win->y + 40 + i * 22, fm_sidebar_names[i], col);
    }

    /* Path bar */
    draw_string(win->x + 130, win->y + 32, "Path: ", 0xA0AAB5);
    draw_string(win->x + 178, win->y + 32, fm_path, 0x00FFFF);
    draw_rect_alpha(win->x + 130, win->y + 50, win->w - 140, 1, 0x445566, 255);

    /* "New File" + "New Folder" + "Delete" buttons, top-right (see fm_click
     * hit-test). Hidden in the aggregate Photos view, which has no single real
     * target directory. Delete is greyed until a file/folder row is selected. */
    if (!fm_photos_view) {
        int by = win->y + 28;
        int bx = win->x + win->w - 96;
        draw_rect_alpha(bx, by, 88, 18, 0x1E5A2E, 230);
        draw_rect(bx, by, 88, 1, 0x33CC66);
        draw_string(bx + 6, by + 5, "+ New Folder", 0xBFFFD0);

        int fx = bx - 82;
        draw_rect_alpha(fx, by, 78, 18, 0x1E3A5A, 230);
        draw_rect(fx, by, 78, 1, 0x3388CC);
        draw_string(fx + 6, by + 5, "+ New File", 0xBFD8FF);

        int dx = fx - 64;
        int armed = (fm_sel_index >= 0 && fm_sel_index < fm_num_files);
        draw_rect_alpha(dx, by, 60, 18, armed ? 0x5A1E1E : 0x252A30, 230);
        draw_rect(dx, by, 60, 1, armed ? 0xCC4444 : 0x445566);
        draw_string(dx + 8, by + 5, "Delete", armed ? 0xFFC0C0 : 0x6A7078);
    }

    /* File grid. Slot 0 is a ".." up-entry whenever we are below root; real
     * entries follow. Folders (name ends in '/') get a folder icon + label so the
     * user can tell what's navigable, exactly as the dir_list trailing slash says. */
    if (fm_num_files == -1) fm_refresh();
    int at_root = (fm_path[0] == '/' && fm_path[1] == 0);
    /* Clamp the vertical scroll so it never runs past the last row. */
    {
        int total_slots = fm_num_files + (at_root ? 0 : 1);
        int lrx, lry; fm_cell(total_slots > 0 ? total_slots - 1 : 0, win->w, &lrx, &lry);
        int max_scroll = lry + 70 - (win->h - 12);
        if (max_scroll < 0) max_scroll = 0;
        if (fm_scroll > max_scroll) fm_scroll = max_scroll;
        if (fm_scroll < 0) fm_scroll = 0;
    }
    int slot = 0;
    if (!at_root) {
        int rx, ry; fm_cell(slot, win->w, &rx, &ry);
        int rely = ry - fm_scroll;
        if (rely >= 56 && rely + 56 <= win->h) {
            int cx = win->x + rx, cy = win->y + rely;
            draw_rect_alpha(cx, cy, 40, 40, 0x554400, 200);   /* up = amber folder */
            draw_rect(cx + 6, cy + 12, 28, 18, 0xFFCC00);
            draw_string(cx + 14, cy + 45, "..", 0xFFCC00);
        }
        slot++;
    }
    for (int i = 0; i < fm_num_files; i++, slot++) {
        int rx, ry; fm_cell(slot, win->w, &rx, &ry);
        int rely = ry - fm_scroll;
        if (rely < 56 || rely + 56 > win->h) continue;   /* scrolled out of view */
        int cx = win->x + rx, cy = win->y + rely;
        if (i == fm_sel_index)   /* selection highlight behind the icon + label */
            draw_rect_alpha(cx - 6, cy - 4, 52, 62, 0x15304A, 210);
        int is_dir = fm_is_dir(fm_files[i]);
        if (is_dir) {
            /* Folder icon (amber tab-top) */
            draw_rect_alpha(cx, cy, 40, 40, 0x3A2E00, 200);
            draw_rect(cx + 6, cy + 8, 12, 4, 0xFFCC00);
            draw_rect(cx + 6, cy + 12, 28, 18, 0xFFCC00);
        } else if (fm_is_image(fm_files[i])) {
            /* Photo icon (framed landscape: sky, sun, mountain) — the visual cue
             * that this file is a picture, and what the Pictures section collects. */
            draw_rect_alpha(cx, cy, 40, 40, 0x0A2A1E, 220);
            draw_rect(cx + 5, cy + 7, 30, 22, 0x2E6EA6);      /* sky */
            draw_rect(cx + 27, cy + 10, 4, 4, 0xFFE060);      /* sun */
            for (int t = 0; t < 12; t++)                      /* mountain */
                draw_rect(cx + 8 + t, cy + 27 - t, 2, t + 1, 0x1E9E5A);
        } else {
            /* File icon (blue page) */
            draw_rect_alpha(cx, cy, 40, 40, 0x0055AA, 200);
            draw_rect(cx + 12, cy + 5, 16, 20, 0x00AAFF);
            draw_rect(cx + 14, cy + 7, 12, 1, 0xFFFFFF);
            draw_rect(cx + 14, cy + 11, 12, 1, 0xFFFFFF);
            draw_rect(cx + 14, cy + 15, 8, 1, 0xFFFFFF);
        }
        /* Name (drop a folder's trailing '/' for display) */
        char short_name[10];
        int ni = 0;
        while (fm_files[i][ni] && fm_files[i][ni] != '/' && ni < 9) {
            short_name[ni] = fm_files[i][ni]; ni++;
        }
        short_name[ni] = 0;
        draw_string(cx - 4, cy + 45, short_name, is_dir ? 0xFFCC00 : 0xDDDDDD);
    }
}
static void fm_click(window_t *win, int mx, int my) {
    /* Sidebar click: jump to the entry's REAL folder (fm_sidebar_paths). Pictures
     * is the type-aware photos view (aggregates image files); the rest list a
     * genuine directory the disk actually carries. */
    if (mx < 120 && my >= 38) {
        int idx = (my - 38) / 22;
        if (idx >= 0 && idx < FM_SIDEBAR_COUNT) {
            fm_sidebar_sel = idx;
            const char *p = fm_sidebar_paths[idx];
            int j = 0; for (; p[j] && j < 126; j++) fm_path[j] = p[j];
            fm_path[j] = 0;
            fm_photos_view = (idx == FM_PICTURES_IDX);
            fm_num_files = -1; /* force refresh */
            fm_sel_index = -1;
            mark_window_dirty(win);
        }
        return;
    }

    /* "New File" / "New Folder" buttons: top-right of the content area. mx/my are
     * window-relative. New Folder = (w-96,28) 88x18; New File sits 82px to its left
     * (78x18). Both hidden/inert in the aggregate Photos view. */
    if (!fm_photos_view && my >= 28 && my < 46) {
        if (mx >= win->w - 96 && mx < win->w - 8) {
            fm_new_folder();          /* creates NEW<n>, forces a re-list on success */
            mark_window_dirty(win);
            return;
        }
        if (mx >= win->w - 178 && mx < win->w - 100) {
            fm_new_file();            /* creates NEW<n>.TXT, forces a re-list */
            mark_window_dirty(win);
            return;
        }
        if (mx >= win->w - 242 && mx < win->w - 182) {
            fm_delete_selected();     /* selected item -> Recycle Bin (no popup) */
            mark_window_dirty(win);
            return;
        }
    }

    /* Grid click: hit-test each slot's 40x40 icon (+ its label band) against the
     * same layout fm_draw used. Slot 0 is ".." when below root; clicking a folder
     * descends, clicking a file does nothing (open is a later feature). */
    if (fm_num_files == -1) fm_refresh();
    int at_root = (fm_path[0] == '/' && fm_path[1] == 0);
    int total = fm_num_files + (at_root ? 0 : 1);
    for (int slot = 0; slot < total; slot++) {
        int rx, ry; fm_cell(slot, win->w, &rx, &ry);
        int rely = ry - fm_scroll;
        /* icon box [rx,rx+40)x[rely,rely+40) + ~15px label below (scroll-adjusted) */
        if (mx >= rx && mx < rx + 44 && my >= rely && my < rely + 56) {
            if (!at_root && slot == 0) { fm_up(); }
            else {
                int i = at_root ? slot : slot - 1;
                if (i >= 0 && i < fm_num_files) {
                    if (fm_is_dir(fm_files[i])) {
                        /* First click selects the folder (so it can be Deleted to
                         * the Bin); clicking the already-selected folder opens it. */
                        if (fm_sel_index == i) fm_enter(fm_files[i]);
                        else fm_sel_index = i;
                    } else {
                        /* Toggle-select a file for the Delete button. */
                        fm_sel_index = (fm_sel_index == i) ? -1 : i;
                    }
                }
            }
            mark_window_dirty(win);
            return;
        }
    }
}

/* ================================================================
 *  APPS — dynamic local app launcher / drawer
 *  Lists installable app ELFs dropped into /APPS on the FAT volume
 *  (sys_dir_list, syscall 20) and launches a REAL process via
 *  tool_exec("/APPS/<NAME>"). "Install" today = drop an .ELF into
 *  /APPS (Files/terminal); Rescan picks it up. Phase 2 will fetch
 *  SUTRA app packages over the network into this same dir — only the
 *  source changes, the launcher does not.
 *  ponytail: launched apps run as their own headless processes
 *  (serial-observable) — third-party windows need a compositor API
 *  INIT doesn't expose yet; add that when a real GUI app ships.
 * ================================================================ */
#define APPS_DIR "/APPS"
#define APPS_MAX 24
static char apps_files[APPS_MAX][64];
static int  apps_num = -1;            /* -1 = needs (re)scan */
static char apps_status[72] = "";     /* real last-launch result */

static void apps_refresh(void) {
    char buf[1024];
    int64_t ret = sys_dir_list(APPS_DIR, buf, sizeof(buf));
    apps_num = 0;
    if (ret <= 0) return;             /* no /APPS dir, or empty */
    if (ret > (int64_t)sizeof(buf)) ret = sizeof(buf);
    int pos = 0;
    while (pos < ret && apps_num < APPS_MAX) {
        if (buf[pos] == 0) { pos++; continue; }
        int i = 0;
        while (pos < ret && buf[pos]) {
            if (i < 63) apps_files[apps_num][i++] = buf[pos];
            pos++;
        }
        apps_files[apps_num][i] = 0;
        /* dir entries carry a trailing '/'; only files are launchable apps */
        if (i > 0 && apps_files[apps_num][i - 1] != '/') apps_num++;
        if (pos < ret && buf[pos] == 0) pos++;
    }
}

#define APPS_ROW_TOP 58
#define APPS_ROW_H   26
static void apps_draw(window_t *win, uint32_t *buf, int pitch) {
    (void)buf; (void)pitch;
    draw_window_frame(win);
    int x = win->x, y = win->y;
    draw_string(x + 14, y + 36, "Installed Apps", 0x00E5FF);

    /* Rescan button (window-relative hit-test in apps_click) */
    int bx = win->w - 78, by = 30;
    draw_rect_alpha(x + bx, y + by, 66, 18, 0x123047, 230);
    draw_rect(x + bx, y + by, 66, 1, 0x2A6E9C);
    draw_string(x + bx + 8, y + by + 5, "Rescan", 0x8FD8F0);

    if (apps_num == -1) apps_refresh();

    if (apps_num == 0) {
        draw_string(x + 14, y + APPS_ROW_TOP + 6, "No apps in /APPS.", 0xAAB4C0);
        draw_string(x + 14, y + APPS_ROW_TOP + 24, "Drop an .ELF there to install.", 0x8895A0);
    } else {
        for (int i = 0; i < apps_num; i++) {
            int ry = y + APPS_ROW_TOP + i * APPS_ROW_H;
            draw_rounded_rect_alpha(x + 12, ry, win->w - 24, APPS_ROW_H - 5, 6, 0x142230, 255);
            draw_string(x + 24, ry + 5, apps_files[i], 0xDDE6EE);
            draw_string(x + win->w - 30, ry + 5, ">", 0x33CC66);
        }
    }

    if (apps_status[0]) draw_string(x + 14, y + win->h - 38, apps_status, 0x9AF0C0);
    /* Honest: no dead "Download" button — network install lands in Phase 2. */
    draw_string(x + 14, y + win->h - 20, "Get more apps: network offline", 0x556270);
}

static void apps_launch(int i) {
    if (i < 0 || i >= apps_num) return;
    char path[128];
    int k = 0;
    for (const char *d = APPS_DIR; *d && k < 120; d++) path[k++] = *d;
    path[k++] = '/';
    for (int j = 0; apps_files[i][j] && k < 127; j++) path[k++] = apps_files[i][j];
    path[k] = 0;

    int pid = tool_exec(path);        /* REAL spawn; PID or negative error */
    int m = 0;
    const char *pre = (pid > 0) ? "Launched " : "Failed: ";
    while (pre[m] && m < 40) { apps_status[m] = pre[m]; m++; }
    for (int j = 0; apps_files[i][j] && m < 60; j++) apps_status[m++] = apps_files[i][j];
    if (pid > 0) {
        const char *t = " PID "; for (int j = 0; t[j] && m < 66; j++) apps_status[m++] = t[j];
        char pstr[16]; u_itoa((uint64_t)pid, pstr);
        for (int j = 0; pstr[j] && m < 71; j++) apps_status[m++] = pstr[j];
    }
    apps_status[m] = 0;
}

static void apps_click(window_t *win, int mx, int my) {
    /* Rescan button */
    if (mx >= win->w - 78 && mx < win->w - 12 && my >= 30 && my < 48) {
        apps_num = -1; apps_status[0] = 0;
        mark_window_dirty(win);
        return;
    }
    if (apps_num == -1) apps_refresh();
    for (int i = 0; i < apps_num; i++) {
        int ry = APPS_ROW_TOP + i * APPS_ROW_H;   /* window-relative, matches apps_draw */
        if (mx >= 12 && mx <= win->w - 12 && my >= ry && my <= ry + APPS_ROW_H - 5) {
            apps_launch(i);
            mark_window_dirty(win);
            return;
        }
    }
}

/* ================================================================
 *  CODE STUDIO (SUTRA STUDIO)
 *  Reference image: left explorer, center editor with line numbers,
 *  right Intent Assistant sidebar with Verify AST / Apply Rule /
 *  Inspect Syscall / Policy Check buttons and Detected Intent display
 * ================================================================ */
static char code_path[64] = "/KEEP.TXT";
static int code_loaded = 0;
static int code_save_status = 0;
/* Verify AST: real request/reply state. A click ships the editor buffer to
 * /AI_SVC.ELF as an AST REQUEST (the same ai_encode path the AI panel uses);
 * the decoded reply is routed back here by seq match in ai_drain_replies().
 * cs_ast_result holds the ACTUAL service verdict text — no keyword guessing,
 * no permanent "safe" claim. */
static char cs_ast_result[32] = "";
static int  cs_ast_pending = 0;
static uint32_t cs_ast_seq = 0;
/* Defined with the SUTRA AI panel below; Verify AST reuses the real path. */
static int ai_send_prompt(const char *prompt);
static uint32_t ai_req_seq;   /* tentative decl; real def initialises it below */
static void cs_set_result(const char *s) {
    int i = 0; while (s[i] && i < 31) { cs_ast_result[i] = s[i]; i++; }
    cs_ast_result[i] = 0;
}

static void codestudio_draw(window_t *win, uint32_t *buf, int pitch) {
    (void)buf; (void)pitch;
    draw_window_frame(win);
    if (!code_loaded) {
        int64_t ret = tool_read_file(code_path, win->text_buf, sizeof(win->text_buf) - 1);
        if (ret < 0) ret = 0;
        if (ret > (int64_t)sizeof(win->text_buf) - 1) ret = sizeof(win->text_buf) - 1;
        win->text_len = ret;
        win->text_buf[win->text_len] = 0; code_loaded = 1;
    }

    /* === File tab header === */
    draw_rect_alpha(win->x + 1, win->y + 28, win->w - 2, 22, 0x1A2233, 255);
    draw_string(win->x + 15, win->y + 33, code_path, 0x00FFCC);
    draw_string(win->x + 15 + 8 * 10, win->y + 33, "x", 0x888888);

    /* === Left explorer panel === */
    int exp_w = 110;
    draw_rect_alpha(win->x + 1, win->y + 50, exp_w, win->h - 51, 0x0D1520, 255);
    draw_string(win->x + 5, win->y + 55, "EXPLORER", 0x888888);
    draw_string(win->x + 10, win->y + 75, code_path, 0x00FFFF);

    /* Save button */
    draw_rounded_rect_alpha(win->x + 10, win->y + 100, 80, 22, 5, 0x0055AA, 255);
    draw_string(win->x + 30, win->y + 105, "SAVE", 0xFFFFFF);
    if (code_save_status == 1) draw_string(win->x + 10, win->y + 128, "Saved OK", 0x00FF00);
    else if (code_save_status == -1) draw_string(win->x + 10, win->y + 128, "Error!", 0xFF5555);

    /* === AST Verify (right sidebar) === */
    int ia_w = 120;
    int ia_x = win->x + win->w - ia_w - 1;
    draw_rect_alpha(ia_x, win->y + 50, ia_w, win->h - 51, 0x0D1520, 255);
    draw_string(ia_x + 5, win->y + 55, "AST Verify", 0xFFFFFF);

    /* Verify AST: sends the editor buffer to the AI service as a real AST
     * REQUEST and shows the decoded verdict. Amber while a reply is pending. */
    draw_rounded_rect_alpha(ia_x + 8, win->y + 82, 100, 22, 5, 0x1A2540, 255);
    draw_string(ia_x + 18, win->y + 87, "Verify AST", cs_ast_pending ? 0xFFCC44 : 0x00FFCC);

    /* Service verdict (real decoded RESULT/ERROR text; empty until first run) */
    draw_string(ia_x + 5, win->y + 118, "Result:", 0x888888);
    draw_string(ia_x + 5, win->y + 136, cs_ast_result, 0x00FFCC);

    /* === Editor area with line numbers === */
    int ed_x = win->x + exp_w + 10;
    /* Scroll: skip the first scroll_offset source lines. The render loop tracks
     * the absolute line number so gutter numbers stay correct when scrolled. */
    int skip = win->scroll_offset;
    int i = 0, skipped = 0;
    while (skip > 0 && i < win->text_len) {
        if (win->text_buf[i] == '\n') { skipped++; skip--; }
        i++;
    }
    int tx = ed_x + 35, ty = win->y + 55;
    int line_num = 1 + skipped;
    char ln_str[4]; u_itoa(line_num, ln_str);
    draw_string(ed_x + 5, ty, ln_str, 0x555555);
    for (; i < win->text_len; i++) {
        char c = win->text_buf[i];
        if (c == '\n') {
            tx = ed_x + 35; ty += 15;
            line_num++;
            u_itoa(line_num, ln_str);
            draw_string(ed_x + 5, ty, ln_str, 0x555555);
            if (ty > win->y + win->h - 20) break;
        } else {
            /* Syntax highlighting */
            uint32_t ch_col = 0xDDDDDD;
            if (c == '(' || c == ')' || c == '{' || c == '}' || c == '[' || c == ']') ch_col = 0xFFDD00;
            else if (c == '"' || c == '\'') ch_col = 0x88DD88;
            else if (c == '=' || c == '+' || c == '-' || c == '*' || c == '/') ch_col = 0xFF8866;
            else if (c == '.' || c == ',') ch_col = 0xAAAADD;
            draw_char(tx, ty, c, ch_col); tx += 8;
            if (tx > win->x + win->w - ia_w - 15) { tx = ed_x + 35; ty += 15; }
        }
    }
    if (win->is_focused) draw_rect(tx, ty, 8, 16, 0x00FF00);
}
static void codestudio_kbd(window_t *win, char c) {
    if (c == 8 && win->text_len > 0) { win->text_len--; win->text_buf[win->text_len] = 0; mark_window_dirty(win); code_save_status = 0; }
    else if ((c >= 32 && c <= 126) || c == '\n') {
        if (win->text_len < 4000) { win->text_buf[win->text_len++] = c; win->text_buf[win->text_len] = 0; mark_window_dirty(win); code_save_status = 0; }
    }
}
static void codestudio_click(window_t *win, int mx, int my) {
    /* Save button */
    if (mx >= 10 && mx <= 90 && my >= 100 && my <= 122) {
        int64_t ret = tool_write_file(code_path, win->text_buf, win->text_len);
        code_save_status = ret < 0 ? -1 : 1;
        mark_window_dirty(win);
    }
    /* Verify AST: encode the editor buffer as a real AST REQUEST and ship it to
     * /AI_SVC.ELF. The decoded reply is routed back to cs_ast_result by seq
     * match in ai_drain_replies() — no local keyword guessing. */
    int ia_x = win->w - 121;
    if (mx >= ia_x + 8 && mx <= ia_x + 108 && my >= 82 && my <= 104) {
        if (ai_send_prompt(win->text_buf)) {
            cs_ast_pending = 1;
            cs_ast_seq = ai_req_seq;   /* ai_send_prompt pre-incremented it */
            ai_wait_begin();
            cs_set_result("verifying...");
        } else {
            cs_ast_pending = 0;
            cs_set_result("svc unreachable");
        }
        mark_window_dirty(win);
    }
}

/* ================================================================
 *  SYSTEM MONITOR
 * ================================================================ */
static void ps_refresh(void) {
    int64_t bytes = sys_proc_stat(ps_cache, sizeof(ps_cache));
    ps_cache_count = bytes > 0 ? bytes / (int64_t)sizeof(struct proc_stat_rec) : 0;
    ps_cache_stale = 0;
}
/* Hardware Telemetry window. The clean 1.webp desktop drops the always-on side
 * panel; this real CPU/Memory/Network/Storage read-out now lives here, opened by
 * the top-bar telemetry glyph or the dock's System icon. Every value is real
 * (CPUID brand, PMM stats, NIC state, FAT volume) — never a fabricated figure. */
static void draw_progress_bar(int x, int y, int w, int h, int percent, uint32_t bg, uint32_t fg);
static void sysmon_draw(window_t *win, uint32_t *buf, int pitch) {
    (void)buf; (void)pitch;
    draw_window_frame(win);
    int tx = win->x + 10, ty = win->y + 32, tw = win->w - 20;

    /* CPU: real brand string from CPUID (via sys_cpu_brand). */
    draw_string(tx, ty, "CPU", 0xA0AAB5);
    char cpu_brand[52];
    if (sys_cpu_brand(cpu_brand, sizeof(cpu_brand)) <= 0) {
        const char *u = "unavailable"; int i = 0; while (u[i]) { cpu_brand[i] = u[i]; i++; } cpu_brand[i] = 0;
    }
    {
        int max_c = tw / 8; if (max_c > 51) max_c = 51;
        int n = 0; while (cpu_brand[n]) n++;
        if (n > max_c) {
            int cut = max_c;
            while (cut > 0 && cpu_brand[cut] != ' ') cut--;
            if (cut < max_c / 2) cut = max_c;
            cpu_brand[cut] = 0;
        }
    }
    draw_string(tx, ty + 18, cpu_brand, 0x00FFFF);

    /* Activity graph: REAL desktop event throughput per interval (cpu_sample). */
    cpu_sample();
    draw_string(tx, ty + 42, "Activity", 0x00FFCC);
    {
        int bw = tw / CPU_GRAPH_N; if (bw < 1) bw = 1;
        int gw = bw * CPU_GRAPH_N;
        int gx = tx, gy = ty + 60, gh = 46;
        draw_rect(gx, gy, gw, gh, 0x0A0F1A);
        for (int i = CPU_GRAPH_N - cpu_ring_fill; i < CPU_GRAPH_N; i++) {
            int v = cpu_ring[i];
            int bh = v * gh / 100; if (bh < 1 && v > 0) bh = 1;
            draw_rect(gx + i * bw, gy + gh - bh, bw, bh, 0x00FFCC);
        }
        draw_border(gx, gy, gw, gh, 0x2A3545);
    }

    /* Memory: real data from the PMM (syscall 42). */
    draw_string(tx, ty + 125, "Memory", 0xA0AAB5);
    uint64_t sys_stats[2];
    sys_sys_stat(sys_stats);
    uint64_t total_mb = sys_stats[0] / (1024 * 1024);
    uint64_t free_mb  = sys_stats[1] / (1024 * 1024);
    uint64_t used_mb  = total_mb - free_mb;
    int mem_pct = total_mb ? (int)((used_mb * 100) / total_mb) : 0;
    draw_progress_bar(tx, ty + 145, tw, 8, mem_pct, 0x2A3545, 0x00FFFF);
    char used_str[32]; int k = 0;
    const char *ul = "Used: "; while (*ul) used_str[k++] = *ul++;
    char umb[16]; u_itoa(used_mb, umb); int ui = 0; while (umb[ui]) used_str[k++] = umb[ui++];
    used_str[k++]='M'; used_str[k++]='B'; used_str[k]=0;
    draw_string(tx, ty + 160, used_str, 0xA0AAB5);
    char free_str[32]; k = 0;
    const char *fl = "Free: "; while (*fl) free_str[k++] = *fl++;
    char fmb[16]; u_itoa(free_mb, fmb); ui = 0; while (fmb[ui]) free_str[k++] = fmb[ui++];
    free_str[k++]='M'; free_str[k++]='B'; free_str[k]=0;
    draw_string(tx + 130, ty + 160, free_str, 0xA0AAB5);

    /* Network: real up/down from the NIC (syscall 36). */
    draw_string(tx, ty + 185, "Network", 0xA0AAB5);
    if (sys_net_state() > 0) draw_string(tx + 90, ty + 185, "up", 0x00FF88);
    else                     draw_string(tx + 90, ty + 185, "down", 0x808890);

    /* Storage: real FAT volume capacity (report-only syscall 48). */
    draw_string(tx, ty + 210, "Storage", 0xA0AAB5);
    uint64_t disk[2];
    if (sys_disk_stat(disk) == 0 && disk[0] > 0) {
        uint64_t d_total_mb = disk[0] / (1024 * 1024);
        uint64_t d_free_mb  = disk[1] / (1024 * 1024);
        uint64_t d_used_mb  = d_total_mb - d_free_mb;
        int d_pct = disk[0] ? (int)(((disk[0] - disk[1]) * 100) / disk[0]) : 0;
        draw_progress_bar(tx, ty + 230, tw, 8, d_pct, 0x2A3545, 0x00FFFF);
        char st[40]; k = 0;
        char b[16]; u_itoa(d_used_mb, b); ui = 0; while (b[ui]) st[k++] = b[ui++];
        st[k++]='M'; st[k++]='B'; st[k++]=' '; st[k++]='/'; st[k++]=' ';
        u_itoa(d_total_mb, b); ui = 0; while (b[ui]) st[k++] = b[ui++];
        st[k++]='M'; st[k++]='B'; st[k]=0;
        draw_string(tx, ty + 245, st, 0xA0AAB5);
    } else {
        draw_string(tx, ty + 230, "unavailable", 0x808890);
    }
}

/* ================================================================
 *  CAPABILITY / SECURITY UI
 * ================================================================ */
static void cap_draw(window_t *win, uint32_t *buf, int pitch) {
    (void)buf; (void)pitch;
    draw_window_frame(win);
    if (ps_cache_stale) ps_refresh();
    draw_string(win->x + 10, win->y + 33, "SUTRA OS Security / Capabilities", 0x00FF00);
    draw_string(win->x + 10, win->y + 55, "PID   NAME       CAPS", 0x00FFFF);
    draw_rect_alpha(win->x + 10, win->y + 70, win->w - 20, 1, 0x445566, 255);
    int y = win->y + 78;
    for (int i = 0; i < ps_cache_count && i < 10; i++) {
        char pstr[16]; u_itoa(ps_cache[i].pid, pstr);
        ps_cache[i].name[15] = 0;
        draw_string(win->x + 10, y, pstr, 0xFFFFFF);
        draw_string(win->x + 50, y, ps_cache[i].name, 0xFFFFFF);
        uint64_t c = ps_cache[i].caps;
        char cbuf[128]; int pos = 0;
        if (c & (1ULL<<0)) { cbuf[pos++]='C'; cbuf[pos++]='O'; cbuf[pos++]='N'; cbuf[pos++]=' '; }
        if (c & (1ULL<<1)) { cbuf[pos++]='P'; cbuf[pos++]='R'; cbuf[pos++]='C'; cbuf[pos++]=' '; }
        if (c & (1ULL<<2)) { cbuf[pos++]='F'; cbuf[pos++]='B'; cbuf[pos++]=' '; }
        if (c & (1ULL<<3)) { cbuf[pos++]='I'; cbuf[pos++]='P'; cbuf[pos++]='C'; cbuf[pos++]=' '; }
        if (c & (1ULL<<4)) { cbuf[pos++]='O'; cbuf[pos++]='B'; cbuf[pos++]='S'; cbuf[pos++]=' '; }
        if (c & (1ULL<<5)) { cbuf[pos++]='R'; cbuf[pos++]='D'; cbuf[pos++]=' '; }
        if (c & (1ULL<<6)) { cbuf[pos++]='W'; cbuf[pos++]='R'; cbuf[pos++]=' '; }
        if (c & (1ULL<<7)) { cbuf[pos++]='A'; cbuf[pos++]='I'; cbuf[pos++]=' '; }
        if (c & (1ULL<<8)) { cbuf[pos++]='I'; cbuf[pos++]='N'; cbuf[pos++]='P'; cbuf[pos++]=' '; }
        cbuf[pos] = 0;
        draw_string(win->x + 130, y, cbuf, 0xFFFF00);
        y += 20;
    }
}

/* ================================================================
 *  SETTINGS
 * ================================================================ */
/* Phase 4.4: the display section is backed by the kernel's NEGOTIATED mode
 * list (SYS_DISPLAY_MODES) — modes the hardware verified by dispi readback at
 * boot, not a hardcoded table. Clicking a mode issues SYS_DISPLAY_SET_MODE;
 * the kernel verifies the hardware took it (readback), grows this process's
 * framebuffer mapping, and desktop_refresh_display() re-reads the geometry and
 * re-clamps every window. The status line always says what really happened. */
static struct display_modes g_disp_modes;
static int g_disp_modes_loaded = 0;
static char g_disp_status[56] = "";
static void settings_load_modes(void) {
    if (g_disp_modes_loaded) return;
    if (sys_display_modes(&g_disp_modes) == 0) g_disp_modes_loaded = 1;
}

/* Real connectivity probe result (filled by the Test Internet button). Honest:
 * blank until run, then "online" only if a real DNS+TCP handshake to a public
 * host actually completed — never a fabricated status. */
static char net_test_result[40] = "";
static void settings_run_nettest(void) {
    /* Same proven DNS->TCP path net_test.elf / http_fetch use, with a short spin
     * so a failing probe returns quickly instead of freezing the click. */
    uint32_t ip = 0; long spin = 400000;
    for (;;) { int r = sys_dns_resolve("example.com", &ip);
               if (r == 1) break;
               if (r < 0 || --spin <= 0) { u_strcpy(net_test_result, "DNS failed (offline?)"); return; }
               sys_yield(); }
    int fd = sys_socket();
    if (fd < 0) { u_strcpy(net_test_result, "socket unavailable"); return; }
    spin = 400000;
    for (;;) { int r = sys_connect(fd, ip, 80);
               if (r == 1) { u_strcpy(net_test_result, "online (example.com:80 OK)"); sys_socket_close(fd); return; }
               if (r < 0 || --spin <= 0) { u_strcpy(net_test_result, "connect failed"); sys_socket_close(fd); return; }
               sys_yield(); }
}

static void settings_draw(window_t *win, uint32_t *buf, int pitch) {
    (void)buf; (void)pitch;
    draw_window_frame(win);
    int x = win->x, y = win->y;

    /* ---- Network & Internet (real NIC state + real connectivity probe) ---- */
    draw_string(x + 10, y + 33, "Network & Internet", 0x00FFCC);
    draw_string(x + 10, y + 58, "Wi-Fi:", 0xFFFFFF);
    if (sys_net_state() > 0) draw_string(x + 80, y + 58, "up", 0x00FF88);
    else                     draw_string(x + 80, y + 58, "down", 0xFF5555);
    draw_rect(x + 10, y + 80, 150, 24, 0x1B3A4A);
    draw_string(x + 22, y + 85, "Test Internet", 0xFFFFFF);
    if (net_test_result[0])
        draw_string(x + 10, y + 114, net_test_result, 0x00E5FF);

    /* ---- Date & Time (real RTC read; hardware clock is read-only) ---- */
    draw_string(x + 10, y + 150, "Date & Time", 0x00FFCC);
    struct rtc_time t; sys_rtc_read(&t);
    char ds[12];
    ds[0]='0'+(t.year/1000)%10; ds[1]='0'+(t.year/100)%10; ds[2]='0'+(t.year/10)%10; ds[3]='0'+t.year%10;
    ds[4]='-'; ds[5]='0'+(t.month/10)%10; ds[6]='0'+t.month%10;
    ds[7]='-'; ds[8]='0'+(t.day/10)%10;  ds[9]='0'+t.day%10; ds[10]=0;
    draw_string(x + 10, y + 174, ds, 0x00E5FF);
    int h = t.hour + tz_offset_hours; while (h < 0) h += 24; while (h >= 24) h -= 24;
    int m = t.minute;
    if (time_24hr) {
        char ts[6] = { '0'+(h/10),'0'+(h%10),':','0'+(m/10),'0'+(m%10),0 };
        draw_string(x + 180, y + 174, ts, 0x00E5FF);
    } else {
        int pm = (h >= 12); int hh = h; if (hh==0) hh=12; else if (hh>12) hh-=12;
        char ts[9] = { (hh>=10)?'0'+(hh/10):' ','0'+(hh%10),':','0'+(m/10),'0'+(m%10),' ',pm?'P':'A','M',0 };
        draw_string(x + 180, y + 174, ts, 0x00E5FF);
    }
    /* Clock format 24H/12H */
    draw_string(x + 10, y + 200, "Format:", 0xFFFFFF);
    draw_rect(x + 90,  y + 195, 50, 22, time_24hr ? 0x00AAFF : 0x2A3545);
    draw_string(x + 100, y + 200, "24H", 0xFFFFFF);
    draw_rect(x + 150, y + 195, 50, 22, !time_24hr ? 0x00AAFF : 0x2A3545);
    draw_string(x + 160, y + 200, "12H", 0xFFFFFF);
    /* Timezone offset (presentation only; the CMOS RTC carries no zone). */
    draw_string(x + 10, y + 228, "Timezone (UTC):", 0xFFFFFF);
    draw_rect(x + 150, y + 223, 24, 22, 0x2A3545);
    draw_string(x + 158, y + 228, "-", 0xFFFFFF);
    char tzs[8]; int ti = 0;
    if (tz_offset_hours >= 0) tzs[ti++] = '+';
    u_itoa(tz_offset_hours, tzs + ti);
    draw_string(x + 184, y + 228, tzs, 0x00FFCC);
    draw_rect(x + 216, y + 223, 24, 22, 0x2A3545);
    draw_string(x + 224, y + 228, "+", 0xFFFFFF);
    draw_string(x + 10, y + 258, "Clock is read-only (no RTC-set syscall).", 0x8895A0);

    /* ---- Display (negotiated VBE dispi modes; a click applies live) ---- */
    settings_load_modes();
    draw_string(x + 10, y + 290, "Display", 0x00FFCC);
    char cur[24]; int ci = 0;
    const char *now = "Now: ";
    for (int k = 0; now[k]; k++) cur[ci++] = now[k];
    if (fb_info.width == 0) { u_strcpy(cur, "Now: unknown"); ci = 12; }
    else {
        ci = 5; u_itoa((int)fb_info.width, cur + ci);
        while (cur[ci]) ci++;
        cur[ci++] = 'x';
        u_itoa((int)fb_info.height, cur + ci);
    }
    draw_string(x + 10, y + 314, cur, 0x00E5FF);
    if (g_disp_modes.count == 0) {
        draw_string(x + 10, y + 338, "no VBE dispi - mode changes unavailable",
                    0x8895A0);
    } else {
        for (uint32_t i = 0; i < g_disp_modes.count && i < 10; i++) {
            int col = (int)(i % 2), row = (int)(i / 2);
            int bx = x + 10 + col * 120, by = y + 338 + row * 26;
            uint32_t active = (fb_info.width == g_disp_modes.w[i] &&
                               fb_info.height == g_disp_modes.h[i]);
            draw_rect(bx, by, 110, 22, active ? 0x00AAFF : 0x2A3545);
            char lbl[14]; int li = 0;
            u_itoa((int)g_disp_modes.w[i], lbl);
            while (lbl[li]) li++;
            lbl[li++] = 'x';
            u_itoa((int)g_disp_modes.h[i], lbl + li);
            draw_string(bx + 12, by + 4, lbl, 0xFFFFFF);
        }
    }
    if (g_disp_status[0]) draw_string(x + 10, y + 452, g_disp_status, 0x00E5FF);
}
static void settings_click(window_t *win, int mx, int my) {
    (void)win;
    /* Test Internet (real DNS + TCP handshake) */
    if (my >= 80 && my <= 104 && mx >= 10 && mx <= 160) {
        u_strcpy(net_test_result, "testing...");
        mark_all_dirty();
        settings_run_nettest();
        mark_all_dirty();
    }
    /* Clock format */
    if (my >= 195 && my <= 217) {
        if (mx >= 90 && mx <= 140) { time_24hr = 1; mark_all_dirty(); }
        else if (mx >= 150 && mx <= 200) { time_24hr = 0; mark_all_dirty(); }
    }
    /* Timezone -/+ (clamped -12..+14) */
    if (my >= 223 && my <= 245) {
        if (mx >= 150 && mx <= 174) { if (tz_offset_hours > -12) tz_offset_hours--; mark_all_dirty(); }
        else if (mx >= 216 && mx <= 240) { if (tz_offset_hours < 14) tz_offset_hours++; mark_all_dirty(); }
    }
    /* Display mode buttons (2 columns x 5 rows of negotiated modes) */
    if (my >= 338 && my <= 468 && g_disp_modes.count > 0) {
        int row = (my - 338) / 26;
        int col = (mx >= 130 && mx <= 240) ? 1 : ((mx >= 10 && mx <= 120) ? 0 : -1);
        if (row >= 0 && row < 5 && col >= 0) {
            uint32_t idx = (uint32_t)(row * 2 + col);
            if (idx < g_disp_modes.count) {
                uint32_t w = g_disp_modes.w[idx], h = g_disp_modes.h[idx];
                if (fb_info.width == w && fb_info.height == h) {
                    u_strcpy(g_disp_status, "already active");
                } else {
                    int rc = sys_display_set_mode(w, h);
                    if (rc > 0) {
                        desktop_refresh_display();  /* re-read geometry, reclamp windows */
                        char st[40]; int si = 0;
                        const char *ap = "applied ";
                        for (int k = 0; ap[k]; k++) st[si++] = ap[k];
                        u_itoa((int)w, st + si);
                        while (st[si]) si++;
                        st[si++] = 'x';
                        u_itoa((int)h, st + si);
                        u_strcpy(g_disp_status, st);
                    } else if (rc == 0) {
                        u_strcpy(g_disp_status, "already active");
                    } else {
                        u_strcpy(g_disp_status, "refused (hardware/policy)");
                    }
                }
                mark_all_dirty();
            }
        }
    }
}

/* ================================================================
 *  SUTRA AI
 * ================================================================ */
static char ai_lines[20][80];
static int ai_num_lines = 0;
static int ai_scroll_max_offset(window_t *win);

static void ai_print(const char *msg) {
    int was_following_latest = !w_ai || w_ai->scroll_offset == 0;
    int old_max_offset = w_ai ? ai_scroll_max_offset(w_ai) : 0;
    if (ai_num_lines < 20) {
        int i = 0; while (msg[i] && i < 79) { ai_lines[ai_num_lines][i] = msg[i]; i++; }
        ai_lines[ai_num_lines][i] = 0; ai_num_lines++;
    } else {
        for (int j = 1; j < 20; j++) for (int i = 0; i < 80; i++) ai_lines[j-1][i] = ai_lines[j][i];
        int i = 0; while (msg[i] && i < 79) { ai_lines[19][i] = msg[i]; i++; }
        ai_lines[19][i] = 0;
    }
    if (w_ai) {
        int new_max_offset = ai_scroll_max_offset(w_ai);
        if (was_following_latest) {
            w_ai->scroll_offset = 0;
        } else {
            w_ai->scroll_offset += old_max_offset - new_max_offset;
            if (w_ai->scroll_offset < -new_max_offset)
                w_ai->scroll_offset = -new_max_offset;
            if (w_ai->scroll_offset > 0) w_ai->scroll_offset = 0;
        }
    }
}

/* ---- AI Memory: persist the chat to disk so it survives reboots and can be
 * browsed / continued. The full history lives on disk (/CHAT.LOG at the FAT root);
 * an in-memory mirror (chatlog_buf) is loaded once, appended to, and rewritten
 * whole. Rewrite (not append) because the VFS has no O_APPEND: we open REPLACE
 * (truncate) if the file exists, else CREAT. Root path because subdir REPLACE is
 * VFS_ENOTSUP (see vfs.c). ponytail: bounded 8 KiB ring — drops the oldest lines
 * when full; raise the cap if deep history matters. Sessions are delimited by a
 * "=== <time> ===" line written on the first message of each boot. */
#define CHATLOG_CAP 8192
static char chatlog_buf[CHATLOG_CAP];
static int  chatlog_len = 0;
static int  chatlog_loaded = 0;
static int  chat_started = 0;   /* has this session written its separator yet? */

static void chatlog_load(void) {
    if (chatlog_loaded) return;
    chatlog_loaded = 1;
    int n = tool_read_file("/CHAT.LOG", chatlog_buf, CHATLOG_CAP - 1);
    chatlog_len = (n > 0) ? n : 0;
    chatlog_buf[chatlog_len] = 0;
}
static void chatlog_flush(void) {
    /* VFS flags (kernel/fs/vfs.h): WRONLY=2, CREAT=4, REPLACE=8. */
    int64_t fd = sys_file_open("/CHAT.LOG", 2u | 8u);      /* replace if it exists */
    if (fd < 0) fd = sys_file_open("/CHAT.LOG", 2u | 4u);  /* else create fresh    */
    if (fd < 0) return;                                     /* honest no-op on fail */
    sys_file_write((int)fd, chatlog_buf, (uint32_t)chatlog_len);
    sys_file_close((int)fd);
}
static void chatlog_append(const char *line) {
    chatlog_load();
    int n = 0; while (line[n]) n++;
    if (chatlog_len + n + 1 >= CHATLOG_CAP) {
        int drop = chatlog_len / 2;                 /* trim oldest half, on a line  */
        while (drop < chatlog_len && chatlog_buf[drop] != '\n') drop++;
        if (drop < chatlog_len) drop++;
        int rem = chatlog_len - drop;
        for (int i = 0; i < rem; i++) chatlog_buf[i] = chatlog_buf[drop + i];
        chatlog_len = rem;
    }
    for (int i = 0; i < n && chatlog_len < CHATLOG_CAP - 2; i++)
        chatlog_buf[chatlog_len++] = line[i];
    chatlog_buf[chatlog_len++] = '\n';
    chatlog_buf[chatlog_len] = 0;
    chatlog_flush();
}
/* Start-of-session separator, written lazily before the first persisted line. */
static void chatlog_begin_session(void) {
    if (chat_started) return;
    chat_started = 1;
    struct rtc_time t; sys_rtc_read(&t);
    char sep[40]; int k = 0;
    const char *p = "=== "; while (*p) sep[k++] = *p++;
    sep[k++]='0'+(t.year/1000)%10; sep[k++]='0'+(t.year/100)%10; sep[k++]='0'+(t.year/10)%10; sep[k++]='0'+t.year%10;
    sep[k++]='-'; sep[k++]='0'+(t.month/10)%10; sep[k++]='0'+t.month%10;
    sep[k++]='-'; sep[k++]='0'+(t.day/10)%10;  sep[k++]='0'+t.day%10;
    sep[k++]=' '; sep[k++]='0'+(t.hour/10)%10; sep[k++]='0'+t.hour%10;
    sep[k++]=':'; sep[k++]='0'+(t.minute/10)%10; sep[k++]='0'+t.minute%10;
    p = " ==="; while (*p) sep[k++] = *p++;
    sep[k] = 0;
    chatlog_append(sep);
}

/*
 * The SUTRA AI panel does NOT interpret prompts or touch the OS itself. It encodes
 * the user's text as a real AST REQUEST frame (ai_encode — the same encoder the
 * service and host tests use) and ships it to /AI_SVC.ELF over CH_AI_REQ. Every
 * action the AI ever takes is decided inside the service, under its policy caps,
 * behind ai_validate_action and the kernel capability gate — never here in the
 * CAP_ALL desktop. Replies (RESULT/ERROR) arrive over CH_AI_RES and are decoded and
 * printed. This is the security boundary the user asked for: the AST is the only
 * route from a prompt to a syscall. */
static ai_arg_t   ai_req_args[AI_ARG_MAX];
static uint8_t    ai_req_tx[AI_FRAME_MAX];
static ai_ipc_reasm_t ai_res_reasm;
static ai_ast_t   ai_res_ast;
static uint32_t   ai_req_seq = 100u;   /* desktop request sequence, distinct base */
static int        ai_waiting = 0;      /* a request is outstanding                */
static uint32_t   ai_wait_seq = 0u;    /* sequence currently shown in Chat        */

/* ---- OS change #1 Phase 1b: interactive approval of a model-PROPOSED mutation.
 * The AI service may propose a mutating action; it sends the EXACT ACTION frame
 * to this desktop over CH_AI_RES. We render a Yes/No modal and, ONLY on a genuine
 * click (sys_read_event, unforgeable by ring 3), send an APPROVAL back over
 * CH_AI_REQ bound to the proposal's seq+opcode. No HMAC: this desktop deliberately
 * does not hold /AI_KEY.BIN — the service accepts us by the CAP_IPC channel + the
 * hardware-driven click (see approval_interactive_ok in ai_service.c). No click /
 * No / dismiss => we send nothing and the service's bounded wait denies the
 * action. The service decides and executes; the desktop only relays the human. */
static int      ai_approve_pending = 0;     /* 1 = approval modal is up        */
static uint32_t ai_approve_seq = 0u;        /* pending proposal's frame seq    */
static uint16_t ai_approve_opcode = 0u;     /* pending proposal's opcode       */
static char     ai_approve_desc[72];        /* human-readable "tool PATH" */
static ai_arg_t ai_apv_args[2];
static uint8_t  ai_apv_tx[128];

static const char *ai_action_name(uint16_t opcode)
{
    switch (opcode) {
    case AI_OP_FS_READ: return "fs.read";
    case AI_OP_FS_WRITE: return "fs.write";
    case AI_OP_FS_APPEND: return "fs.append";
    case AI_OP_FS_EXISTS: return "fs.exists";
    case AI_OP_FS_GLOB: return "fs.glob";
    case AI_OP_FS_GREP: return "fs.grep";
    case AI_OP_FS_EDIT: return "fs.edit";
    case AI_OP_FS_PATCH: return "fs.patch";
    case AI_OP_FS_ROLLBACK: return "fs.rollback";
    case AI_OP_FS_MKDIR: return "fs.mkdir";
    case AI_OP_FS_DELETE: return "fs.delete";
    case AI_OP_FS_RENAME: return "fs.rename";
    case AI_OP_BIN_RESTORE: return "bin.restore";
    case AI_OP_BIN_EMPTY: return "bin.empty";
    case AI_OP_WS_LIST: return "workspace.list";
    case AI_OP_PROC_SPAWN: return "process.spawn";
    case AI_OP_PROC_WAIT: return "process.wait";
    case AI_OP_BUILD_INVOKE: return "build.invoke";
    case AI_OP_TEST_RUN: return "test.run";
    default: return 0;
    }
}

/* Build an honest one-line description of the proposed action for the modal.
 * The stable registry name plus the first path/string argument gives the human
 * the actual operation and target, rather than an opaque numeric opcode. */
static void ai_describe_proposal(const ai_ast_t *a, char *out, int cap)
{
    int m = 0;
    const char *name = ai_action_name(a->opcode);
    const char *p = name ? name : "action #";
    while (*p && m < cap - 1) { out[m++] = *p++; }
    if (!name) {
        char d[8]; int dn = 0; uint32_t v = a->opcode;
        if (v == 0u) { d[dn++] = '0'; }
        while (v && dn < 8) { d[dn++] = (char)('0' + (v % 10u)); v /= 10u; }
        while (dn > 0 && m < cap - 1) out[m++] = d[--dn];
    }
    for (uint16_t i = 0; i < a->n_args; i++) {
        if (a->args[i].type == AI_T_STR || a->args[i].type == AI_T_PATH) {
            if (m < cap - 2) { out[m++] = ' '; }
            const char *s = a->args[i].s;
            while (*s && m < cap - 1) { out[m++] = *s++; }
            break;
        }
    }
    out[m] = 0;
}

/* Relay a human YES: send an APPROVAL [u64 seq, u64 opcode] over CH_AI_REQ. */
static int ai_send_approval(uint32_t seq, uint16_t opcode)
{
    ai_apv_args[0].type = AI_T_U64; ai_apv_args[0].len = 8u; ai_apv_args[0].u = seq;
    ai_apv_args[1].type = AI_T_U64; ai_apv_args[1].len = 8u; ai_apv_args[1].u = opcode;
    uint32_t len = ai_encode(AI_KIND_APPROVAL, seq, opcode, ai_apv_args, 2u,
                             ai_apv_tx, sizeof(ai_apv_tx));
    if (len == 0u) { return 0; }
    return ai_ipc_send_frame(CH_AI_REQ, ai_apv_tx, len);
}

/* Send the current prompt as an AST REQUEST. Returns 1 if the frame reached the
 * service channel. The prompt is a single AI_T_STR arg (opcode 0: not a tool call —
 * the service routes it to the model). */
static int ai_send_prompt(const char *prompt) {
    ai_arg_set_str(&ai_req_args[0], AI_T_STR, prompt);
    uint32_t len = ai_encode(AI_KIND_REQUEST, ++ai_req_seq, 0u, ai_req_args, 1u,
                             ai_req_tx, sizeof(ai_req_tx));
    if (len == 0u) { return 0; }
    return ai_ipc_send_frame(CH_AI_REQ, ai_req_tx, len);
}

/* Native model inference can take minutes on a CPU-only VM. Keep the request
 * pending and report slow inference instead of presenting it as a dead service. */
#define AI_SLOW_REPLY_NOTICE_MS 120000u
static uint64_t ai_wait_started_ms;
static uint64_t ai_wait_last_frame_ms;
static int ai_slow_reply_notice_sent;

static void ai_wait_begin(void)
{
    uint64_t now = sys_uptime_ms();
    ai_wait_started_ms = now;
    ai_wait_last_frame_ms = now;
    ai_slow_reply_notice_sent = 0;
}

static void ai_chat_wait_begin(void)
{
    ai_waiting = 1;
    ai_wait_seq = ai_req_seq;
    ai_wait_begin();
}

/* Small, honest status indicator shared by the Chat and Terminal title bars.
 * "IPC online" means the service process was spawned; it deliberately does not
 * imply that the model package is present or that a request has completed. */
static void draw_ai_link_badge(int x, int y, int working)
{
    const char *label;
    char elapsed[16];
    char working_label[32];
    uint32_t color;
    if (working) {
        int n = 0;
        u_itoa((sys_uptime_ms() - ai_wait_started_ms) / 1000u, elapsed);
        working_label[n++] = 'w'; working_label[n++] = 'o';
        working_label[n++] = 'r'; working_label[n++] = 'k';
        working_label[n++] = 'i'; working_label[n++] = 'n';
        working_label[n++] = 'g'; working_label[n++] = ' ';
        for (int i = 0; elapsed[i] && n < (int)sizeof(working_label) - 2; i++)
            working_label[n++] = elapsed[i];
        working_label[n++] = 's'; working_label[n] = 0;
        label = working_label;
        color = 0xFFCC44;
    } else if (ai_service_started) {
        label = "IPC online";
        color = 0x00E5A0;
    } else {
        label = "offline";
        color = 0xFF6677;
    }
    draw_circle(x + 4, y + 9, 3, color);
    draw_string(x + 12, y, label, color);
}

/* Non-blocking: drain any completed reply frame from the service and print it.
 * Called from the event loop's idle branch so the panel stays responsive. Decodes
 * with the real ai_decode (framing/CRC/argtype all enforced) — a corrupt reply is
 * dropped, never rendered as if trustworthy. */
static void ai_drain_replies(void) {
    int32_t rc = ai_ipc_poll_frame(CH_AI_RES, &ai_res_reasm);
    if (rc <= 0) {
        if ((ai_waiting || cs_ast_pending || term_ai_pending) &&
            !ai_slow_reply_notice_sent &&
            sys_uptime_ms() - ai_wait_last_frame_ms >= AI_SLOW_REPLY_NOTICE_MS) {
            if (ai_waiting)
                ai_print("SUTRA AI: still working; inference is taking longer than expected.");
            if (cs_ast_pending) cs_set_result("inference still running");
            if (term_ai_pending)
                term_print("   SUTRA AI: still working; inference is slow");
            ai_slow_reply_notice_sent = 1;
            mark_all_dirty();
        }
        return;
    }
    ai_wait_last_frame_ms = sys_uptime_ms();
    int rej = ai_decode(ai_res_reasm.buf, (uint32_t)rc, &ai_res_ast);
    ai_ipc_reasm_init(&ai_res_reasm);
    if (rej != AI_REJ_OK) {
        if (cs_ast_pending && ai_res_ast.seq == cs_ast_seq) { cs_ast_pending = 0; cs_set_result("decode error"); }
        else if (term_ai_pending && ai_res_ast.seq == term_ai_seq) { term_ai_pending = 0; term_print("   SUTRA AI: [reply decode error]"); }
        else { ai_waiting = 0; ai_print("SUTRA AI: [reply decode error]"); }
        mark_all_dirty(); return;
    }
    /* OS change #1 Phase 1b: an ACTION frame on CH_AI_RES is a PROPOSAL — the AI
     * service asking a human to approve a mutating action. Arm the Yes/No modal;
     * nothing is sent back until a genuine click (see the event loop). */
    if (ai_res_ast.kind == AI_KIND_ACTION) {
        ai_approve_seq    = ai_res_ast.seq;
        ai_approve_opcode = ai_res_ast.opcode;
        ai_describe_proposal(&ai_res_ast, ai_approve_desc, (int)sizeof(ai_approve_desc));
        ai_approve_pending = 1;
        mark_all_dirty();
        return;
    }
    /* Route a Verify AST reply (matched by request seq) to Code Studio's panel
     * instead of the AI chat log — the actual decoded RESULT/ERROR verdict. */
    if (cs_ast_pending && ai_res_ast.seq == cs_ast_seq) {
        if (ai_res_ast.kind == AI_KIND_RESULT) {
            if (ai_res_ast.n_args >= 3u && ai_res_ast.args[2].type == AI_T_STR)
                cs_set_result(ai_res_ast.args[2].s);
            else if (ai_res_ast.n_args >= 1u && ai_res_ast.args[0].type == AI_T_U64)
                cs_set_result(ai_res_ast.args[0].u == 0u ? "AST OK" : "AST non-zero");
            else cs_set_result("AST OK");
            if (!(ai_res_ast.n_args >= 2u && ai_res_ast.args[1].type == AI_T_U64 &&
                  ai_res_ast.args[1].u == 1u))
                cs_ast_pending = 0;
        } else if (ai_res_ast.kind == AI_KIND_ERROR) {
            cs_ast_pending = 0;
            cs_set_result("rejected by svc");
        } else {
            cs_ast_pending = 0;
            cs_set_result("unexpected reply");
        }
        mark_all_dirty();
        return;
    }
    /* Route a sutra-shell fall-through reply (matched by request seq) into the
     * terminal, streamed: each RESULT "more" chunk is a line; args[1]==0 is final. */
    if (term_ai_pending && ai_res_ast.seq == term_ai_seq) {
        if (ai_res_ast.kind == AI_KIND_RESULT) {
            if (ai_res_ast.n_args >= 3u && ai_res_ast.args[2].type == AI_T_STR
                && ai_res_ast.args[2].s[0]) {
                char line[80] = "   "; int m = 3;
                const char *s = ai_res_ast.args[2].s;
                while (*s && m < 79) line[m++] = *s++;
                line[m] = 0;
                term_print(line);
            }
            int final = !(ai_res_ast.n_args >= 2u && ai_res_ast.args[1].type == AI_T_U64
                          && ai_res_ast.args[1].u == 1u);
            if (final) term_ai_pending = 0;
        } else if (ai_res_ast.kind == AI_KIND_ERROR) {
            term_print("   SUTRA AI: request rejected by service");
            term_ai_pending = 0;
        } else {
            term_ai_pending = 0;
        }
        mark_all_dirty();
        return;
    }
    /* RESULT: args = err(u64), obs_delta(u64), [text(str)]. Print the text if any,
     * else name the error code so an empty honest failure is still legible. */
    if (ai_res_ast.kind == AI_KIND_RESULT) {
        int chat_reply = ai_waiting && ai_res_ast.seq == ai_wait_seq;
        int final = !(ai_res_ast.n_args >= 2u && ai_res_ast.args[1].type == AI_T_U64
                      && ai_res_ast.args[1].u == 1u);
        if (ai_res_ast.n_args >= 3u && ai_res_ast.args[2].type == AI_T_STR) {
            char line[80] = "SUTRA AI: "; int m = 10;
            const char *s = ai_res_ast.args[2].s;
            const char *log_text = s;
            while (*s && m < 79) line[m++] = *s++;
            line[m] = 0;
            ai_print(line);
            if (!chat_reply || log_text[0] != '[' ||
                (log_text[1] != 'w' && log_text[1] != 't'))
                chatlog_append(line);   /* persist the real reply to /CHAT.LOG */
        } else if (ai_res_ast.n_args >= 2u &&
                   ai_res_ast.args[0].type == AI_T_U64 &&
                   ai_res_ast.args[1].type == AI_T_U64 &&
                   ai_res_ast.args[0].u == 0u &&
                   ai_res_ast.args[1].u == 0u) {
            /* Successful final marker for a streamed reply; no text to render. */
        } else if (ai_res_ast.n_args >= 1u && ai_res_ast.args[0].type == AI_T_U64) {
            ai_print(ai_res_ast.args[0].u == 0u
                     ? "SUTRA AI: ok" : "SUTRA AI: (no output; non-zero result)");
        }
        if (chat_reply && final) ai_waiting = 0;
        mark_all_dirty();
        return;
    } else if (ai_res_ast.kind == AI_KIND_ERROR) {
        if (ai_waiting && ai_res_ast.seq == ai_wait_seq) {
            ai_waiting = 0;
            ai_print("SUTRA AI: request rejected by service");
            mark_all_dirty();
            return;
        }
        ai_print("SUTRA AI: request rejected by service");
    }
    mark_all_dirty();
}

/* --- AI Memory: continue-from-past-chat routing ---------------------------
 * A prompt that references earlier work searches the saved sessions in
 * /CHAT.LOG and feeds a short snippet of the chosen one back to the model.
 * Honest ceiling: a model prompt is ONE AI_T_STR capped at AI_STR_MAX (255)
 * bytes, so only a tail snippet of the chosen chat is fed as context — the full
 * history stays browsable in the AI Memory window, never dumped into one prompt.
 * ponytail: 255-byte context window; a real summariser would compress more. */
static int  mem_await_pick = 0;      /* AI terminal is waiting for a session #   */
static char mem_pending_req[80];     /* the user's request, held across the pick */

static int mem_wants_continue(const char *s) {
    return str_contains(s, "continue") || str_contains(s, "previous") ||
           str_contains(s, "earlier")  || str_contains(s, "before")   ||
           str_contains(s, "last time")|| str_contains(s, "last chat")||
           str_contains(s, "resume");
}

/* Index session separators ("=== " at a line start) in chatlog_buf. Returns the
 * count, filling starts[] with each separator's byte offset (up to max). */
static int mem_sessions(int *starts, int max) {
    chatlog_load();
    int n = 0;
    for (int i = 0; i + 2 < chatlog_len && n < max; i++) {
        if ((i == 0 || chatlog_buf[i - 1] == '\n') &&
            chatlog_buf[i] == '=' && chatlog_buf[i + 1] == '=' && chatlog_buf[i + 2] == '=')
            starts[n++] = i;
    }
    return n;
}

/* End offset of the session that begins at `start` (next separator, or EOF). */
static int mem_session_end(int start) {
    for (int i = start + 3; i + 1 < chatlog_len; i++)
        if (chatlog_buf[i - 1] == '\n' && chatlog_buf[i] == '=' && chatlog_buf[i + 1] == '=')
            return i;
    return chatlog_len;
}

/* Feed the TAIL of session [start,end) plus the held request to the model as one
 * <=255-byte prompt (that is where "continue" naturally resumes). */
static void mem_continue_session(int start, const char *req) {
    int end = mem_session_end(start);
    char p[256]; int k = 0;
    const char *pre = "[continuing earlier chat] ";
    for (const char *c = pre; *c && k < 255; c++) p[k++] = *c;
    int reqlen = 0; while (req[reqlen]) reqlen++;
    int budget = 255 - k - reqlen - 4;          /* room for " :: " + request */
    if (budget < 0) budget = 0;
    int snip_from = end - budget; if (snip_from < start) snip_from = start;
    for (int i = snip_from; i < end && k < 251; i++)
        p[k++] = (chatlog_buf[i] == '\n') ? ' ' : chatlog_buf[i];
    if (k < 251) { p[k++] = ' '; p[k++] = ':'; p[k++] = ':'; p[k++] = ' '; }
    for (const char *c = req; *c && k < 255; c++) p[k++] = *c;
    p[k] = 0;
    if (ai_send_prompt(p)) { ai_chat_wait_begin(); ai_print("SUTRA AI: ..."); }
    else ai_print("SUTRA AI: [could not reach AI service]");
}

/* Handle a "continue earlier chat" prompt. Returns 1 (always consumes the line).
 * 0 prior sessions -> honest note; 1 -> resume it; many -> list + await a pick. */
static int mem_handle_continue(const char *req) {
    int starts[16];
    int n = mem_sessions(starts, 16);
    int prior = n - 1;   /* the just-started current session is the last separator */
    if (prior <= 0) { ai_print("SUTRA AI: no matching saved chat yet."); return 1; }
    if (prior == 1) { mem_continue_session(starts[0], req); return 1; }
    ai_print("SUTRA AI: which chat? reply with a number:");
    for (int i = 0; i < prior && i < 9; i++) {
        char row[80]; int k = 0;
        row[k++] = (char)('1' + i); row[k++] = ')'; row[k++] = ' ';
        for (int j = starts[i]; j < chatlog_len && chatlog_buf[j] != '\n' && k < 78; j++)
            row[k++] = chatlog_buf[j];
        row[k] = 0;
        ai_print(row);
    }
    int rl = 0; while (req[rl] && rl < 78) { mem_pending_req[rl] = req[rl]; rl++; }
    mem_pending_req[rl] = 0;
    mem_await_pick = 1;
    return 1;
}
/* Stage-1 AI terminal, styled to the SUTRA AI mockup (4.png): greeting card +
 * suggestion chips shown while the conversation is empty, then a scrollback view,
 * with a rounded "Ask anything..." input + send button at the bottom.
 *
 * Honest scope: each chip SENDS its label as a real natural-language prompt over
 * the existing AST/IPC pipe (ai_send_prompt → /AI_SVC.ELF → real model). They are
 * conversation shortcuts, not fake action buttons — the agentic loop may select a
 * registered tool, with capability checks and approval where required. Some actions,
 * like Git inspection, still report their real implementation status. */
static const char *ai_chips[] = {
    "Create a Python project",
    "Run a terminal command",
    "Explain this error",
    "Open my project",
    "Show Git changes",
    "Launch dev environment",
};
#define AI_NCHIPS   6
#define AI_CHIP_X   12   /* left/right inset, window-relative                */
#define AI_CHIP_H   28
#define AI_CHIP_GAP 7
#define AI_CHIPS_TOP 116 /* y of first chip, window-relative                 */

static int ai_scroll_max_offset(window_t *win) {
    int maxchars = (win->w - 24) / 8;
    if (maxchars < 8) maxchars = 8;
    if (maxchars > 120) maxchars = 120;
    int maxrows = (win->h - 76) / 15;
    if (maxrows < 1) maxrows = 1;
    int total = 0;
    for (int i = 0; i < ai_num_lines; i++) {
        int len = 0; while (ai_lines[i][len]) len++;
        int rows = (len + maxchars - 1) / maxchars;
        total += rows > 0 ? rows : 1;
    }
    return total > maxrows ? total - maxrows : 0;
}

static void ai_draw(window_t *win, uint32_t *buf, int pitch) {
    (void)buf; (void)pitch;
    draw_window_frame(win);
    int cx = win->x, cy = win->y;
    int input_y = cy + win->h - 40;
    draw_ai_link_badge(cx + 88, cy + 7, ai_waiting);

    if (ai_num_lines == 0) {
        /* Greeting card (font has no emoji; the mockup's 👋 is dropped honestly). */
        draw_string(cx + 14, cy + 42, "Hey! I'm Sutra.", 0x00E5FF);
        draw_string(cx + 14, cy + 64, "Your AI development", 0xAAB4C0);
        draw_string(cx + 14, cy + 80, "companion.", 0xAAB4C0);
        draw_string(cx + 14, cy + 100, "What can I help with?", 0x8895A0);
        for (int i = 0; i < AI_NCHIPS; i++) {
            int chy = cy + AI_CHIPS_TOP + i * (AI_CHIP_H + AI_CHIP_GAP);
            draw_rounded_rect_alpha(cx + AI_CHIP_X, chy, win->w - 2 * AI_CHIP_X,
                                    AI_CHIP_H, 8, 0x1B2A3A, 255);
            draw_string(cx + AI_CHIP_X + 12, chy + 6, ai_chips[i], 0x00C8E6);
        }
        /* Recording-friendly explanation of the two surfaces: this is a real
         * shared-service label, not a decorative claim about model readiness. */
        int sy = cy + 346;
        draw_rounded_rect_alpha(cx + 14, sy, win->w - 28, 54, 8, 0x0E1A26, 235);
        draw_circle(cx + 28, sy + 18, 4, ai_service_started ? 0x00E5A0 : 0xFF6677);
        draw_string(cx + 40, sy + 10, ai_service_started ? "Chat + Terminal share guest IPC"
                                                         : "Guest AI service is not running", 0xD7E5EE);
        draw_string(cx + 40, sy + 29, "Mutating actions pause for your approval.", 0x7F96A5);
    } else {
        /* Conversation scrollback: '>' lines are the user's echo (muted), the rest
         * are real service replies (cyan). Long lines WRAP to the window width and
         * the newest wrapped rows that fit are shown (so text is readable without
         * resizing the window). */
        int top = cy + 36;
        int maxchars = (win->w - 24) / 8; if (maxchars < 8) maxchars = 8;
        if (maxchars > 120) maxchars = 120;
        int maxrows = (input_y - top) / 15; if (maxrows < 1) maxrows = 1;
        /* Count total wrapped rows so we can drop the oldest and keep the newest. */
        int total = ai_scroll_max_offset(win) + maxrows;
        int skip = total > maxrows ? total - maxrows + win->scroll_offset : 0;
        if (skip < 0) skip = 0;
        if (skip > total - maxrows) skip = total - maxrows;
        int y = top, drawn = 0;
        for (int i = 0; i < ai_num_lines && y + 15 <= input_y; i++) {
            uint32_t color = (ai_lines[i][0] == '>') ? 0x8895A0 : 0x00E5FF;
            if (str_contains(ai_lines[i], "[working]")) color = 0xFFCC44;
            else if (str_contains(ai_lines[i], "[verified]")) color = 0x00FF88;
            else if (str_contains(ai_lines[i], "[tool refused]")) color = 0xFFAA55;
            int len = 0; while (ai_lines[i][len]) len++;
            for (int off = 0; off == 0 || off < len; off += maxchars) {
                if (drawn++ < skip) continue;
                if (y + 15 > input_y) break;
                char seg[128]; int k = 0;
                for (int j = off; j < len && k < maxchars && k < 127; j++) seg[k++] = ai_lines[i][j];
                seg[k] = 0;
                draw_string(cx + 12, y, seg, color);
                y += 15;
            }
        }
    }

    /* Rounded input + send button. */
    draw_rounded_rect_alpha(cx + 12, input_y, win->w - 24, 28, 8, 0x16222F, 255);
    if (win->text_len > 0)
        draw_string(cx + 22, input_y + 6, win->text_buf, 0xFFFFFF);
    else
        draw_string(cx + 22, input_y + 6, "Ask anything...", 0x556270);
    int sbx = cx + win->w - 26, sby = input_y + 14;
    draw_circle(sbx, sby, 10, 0x00A9CC);
    draw_string(sbx - 4, sby - 8, ">", 0x08121A);
    if (win->is_focused && g_caret_blink)
        draw_rect(cx + 22 + win->text_len * 8, input_y + 6, 2, 16, 0x00E5FF);   /* blinking caret: chat ready for typing */
}

/* Chip hit-test: chips exist only in the empty-greeting state. A hit sends the
 * chip's label as a REAL prompt through the same path as typing it. */
static void ai_click(window_t *win, int mx, int my) {
    if (ai_num_lines != 0) return;
    for (int i = 0; i < AI_NCHIPS; i++) {
        int chy = AI_CHIPS_TOP + i * (AI_CHIP_H + AI_CHIP_GAP);
        if (mx >= AI_CHIP_X && mx <= win->w - AI_CHIP_X &&
            my >= chy && my <= chy + AI_CHIP_H) {
            char p[100]; int k = 0;
            p[k++] = '>'; p[k++] = ' ';
            for (const char *s = ai_chips[i]; *s && k < 98; s++) p[k++] = *s;
            p[k] = 0;
            ai_print(p);
            chatlog_begin_session();
            chatlog_append(p);   /* persist the user's line to /CHAT.LOG */
            if (ai_send_prompt(ai_chips[i])) {
                ai_chat_wait_begin();
                ai_print("SUTRA AI: ...");
            } else {
                ai_print("SUTRA AI: [could not reach AI service]");
            }
            mark_window_dirty(win);
            return;
        }
    }
}
static void ai_kbd(window_t *win, char c) {
    if (c == 8 && win->text_len > 0) { win->text_len--; win->text_buf[win->text_len] = 0; mark_window_dirty(win); }
    else if (c >= 32 && c <= 126 && win->text_len < 79) { win->text_buf[win->text_len++] = c; win->text_buf[win->text_len] = 0; mark_window_dirty(win); }
    else if (c == '\n' || c == '\r') {
        if (win->text_len > 0) {
            char p[100]; int k = 0;
            p[k++] = '>'; p[k++] = ' ';
            for (int i = 0; i < win->text_len; i++) p[k++] = win->text_buf[i];
            p[k] = 0;
            ai_print(p);
            char *input = win->text_buf;

            /* Two local, deterministic builtins only — they touch no OS state and
             * asking the model to clear a scrollback would be absurd. EVERYTHING
             * ELSE is a natural-language prompt: it is encoded as a real AST REQUEST
             * and sent to /AI_SVC.ELF. The desktop never interprets intent or issues
             * a syscall on the model's behalf; the AST is the only route from this
             * text to any action, decided under the service's policy caps and the
             * kernel capability gate. Replies stream back over CH_AI_RES (drained in
             * the event loop) — including an honest "model unavailable" until the
             * SUTRA model is provisioned. */
            if (mem_await_pick) {
                /* AI Memory: a pending "which chat?" resolves to a session #. */
                mem_await_pick = 0;
                int sel = 0;
                for (const char *d = input; *d; d++) if (*d >= '0' && *d <= '9') sel = sel * 10 + (*d - '0');
                int starts[16]; int prior = mem_sessions(starts, 16) - 1;
                if (sel >= 1 && sel <= prior) mem_continue_session(starts[sel - 1], mem_pending_req);
                else ai_print("SUTRA AI: no such chat number.");
            } else if (str_contains(input, "clear")) {
                ai_num_lines = 0;
            } else if (str_contains(input, "help")) {
                ai_print("SUTRA AI: type a request in plain language.");
                ai_print("  It is sent to the AI service as an AST frame.");
                ai_print("  Every action passes the capability gate.");
                ai_print("  Local builtins: clear, help.");
            } else if (mem_wants_continue(input)) {
                /* Reference to earlier work -> search saved chats, feed a snippet. */
                chatlog_begin_session();
                chatlog_append(p);
                mem_handle_continue(input);
            } else if (fetch_handle(input, ai_print)) {
                /* A URL in the natural-language line -> real web fetch now. The model
                 * reading/summarizing the page (cite, answer) arrives with the agentic
                 * tool-loop; surface-first shows the real server bytes, honestly. */
                chatlog_begin_session();
                chatlog_append(p);
            } else {
                if (ai_waiting) {
                    ai_print("SUTRA AI: still working; wait for the current reply");
                } else {
                    chatlog_begin_session();
                    chatlog_append(p);   /* persist the user's line to /CHAT.LOG */
                    if (ai_send_prompt(input)) {
                        ai_chat_wait_begin();
                        ai_print("SUTRA AI: ...");   /* awaiting service reply over IPC */
                    } else {
                        ai_print("SUTRA AI: [could not reach AI service]");
                    }
                }
            }
            win->text_len = 0; win->text_buf[0] = 0;
        }
        mark_window_dirty(win);
    }
}

/* --- Quick Access panel (opened by the top-bar S glyph) -------------------
 * A 2x3 grid of tiles, each an existing dock icon + label, that toggles a REAL
 * app window — every target is already built (w_sys/w_ai/w_term/w_mem/w_set/
 * w_fm). Layout is window-relative so qa_click hit-tests the same rects. */
#define QA_COLS   2
#define QA_TILE_W 100
#define QA_TILE_H 82
#define QA_PAD_X  12
#define QA_PAD_Y  34   /* below the title bar */
#define QA_GAP    6

#define QA_TILES 7
static const char *qa_labels[QA_TILES] = {
    "Hardware", "Chats", "Terminal", "AI Memory", "Settings", "Files",
    "Apps",
};

static void qa_tile_rect(int i, int *rx, int *ry) {
    int col = i % QA_COLS, row = i / QA_COLS;
    *rx = QA_PAD_X + col * (QA_TILE_W + QA_GAP);
    *ry = QA_PAD_Y + row * (QA_TILE_H + QA_GAP);
}

static void qa_draw(window_t *win, uint32_t *buf, int pitch) {
    (void)buf; (void)pitch;
    draw_window_frame(win);
    /* icons[i]==0 -> Apps grid glyph drawn inline. Studio + Caps tiles were
     * removed from Quick Access (their windows still exist but are no longer
     * surfaced here). */
    const uint8_t *icons[QA_TILES] = {
        asset_dock_mon_data, asset_dock_sutra_data, asset_dock_term_data,
        asset_dock_note_data, asset_dock_set_data, asset_dock_files_data,
        0,
    };
    for (int i = 0; i < QA_TILES; i++) {
        int rx, ry; qa_tile_rect(i, &rx, &ry);
        int x = win->x + rx, y = win->y + ry;
        draw_rounded_rect_alpha(x, y, QA_TILE_W, QA_TILE_H, 10, 0x1B2A3A, 255);
        int gx = x + (QA_TILE_W - 50) / 2, gy = y + 6;
        if (icons[i]) {
            draw_bitmap(gx, gy, 50, 50, icons[i]);
        } else {                      /* Apps: 2x2 app-grid glyph */
            for (int r = 0; r < 2; r++)
                for (int c = 0; c < 2; c++)
                    draw_rounded_rect_alpha(gx + 8 + c * 22, gy + 8 + r * 22, 16, 16, 4, 0x00C8E6, 255);
        }
        int lw = 0; while (qa_labels[i][lw]) lw++;
        draw_string(x + (QA_TILE_W - lw * 8) / 2, y + QA_TILE_H - 16, qa_labels[i], 0xCFE6F2);
    }
}

static void qa_click(window_t *win, int mx, int my) {
    window_t *targets[QA_TILES] = {
        w_sys, w_ai, w_term, w_mem, w_set, w_fm, w_apps
    };
    for (int i = 0; i < QA_TILES; i++) {
        int rx, ry; qa_tile_rect(i, &rx, &ry);
        if (mx >= rx && mx <= rx + QA_TILE_W && my >= ry && my <= ry + QA_TILE_H) {
            win->is_visible = 0; win->is_focused = 0;   /* hide the panel after a pick */
            dock_toggle(targets[i]);
            mark_all_dirty();
            return;
        }
    }
}
/* QA_MEM_FUNCS_MARKER */

/* --- AI Memory window: browse saved chats from /CHAT.LOG -------------------
 * Reads the on-disk chat log (mirrored in chatlog_buf, always flushed) and
 * lists each session's "=== time ===" separator as a clickable row; the
 * selected session's scrollback is shown below. Reading from disk is NOT bound
 * by the 255-byte model prompt cap — that cap only limits what a "continue"
 * prompt feeds back to the model (see mem_continue_session). */
static int mem_sel = 0;   /* selected session index (0-based) */

static void mem_draw(window_t *win, uint32_t *buf, int pitch) {
    (void)buf; (void)pitch;
    draw_window_frame(win);
    chatlog_load();
    int cx = win->x, cy = win->y;
    draw_string(cx + 12, cy + 30, "Saved chats (click to view):", 0x8895A0);

    int starts[16];
    int n = mem_sessions(starts, 16);
    if (n == 0) {
        draw_string(cx + 12, cy + 54, "No saved chats yet.", 0x556270);
        return;
    }
    int ry = cy + 50;
    for (int i = 0; i < n && i < 12; i++) {
        uint32_t col = (i == mem_sel) ? 0x00E5FF : 0xAAB4C0;
        char row[40]; int k = 0;
        for (int j = starts[i]; j < chatlog_len && chatlog_buf[j] != '\n' && k < 38; j++)
            row[k++] = chatlog_buf[j];
        row[k] = 0;
        draw_string(cx + 16, ry, row, col);
        ry += 16;
    }
    /* Selected session scrollback below the list. */
    if (mem_sel < 0 || mem_sel >= n) return;
    int s = starts[mem_sel], e = mem_session_end(s);
    int p = s; while (p < e && chatlog_buf[p] != '\n') p++;  /* skip separator line */
    if (p < e) p++;
    int y = ry + 10, from = p;
    for (int i = p; i <= e; i++) {
        if (i == e || chatlog_buf[i] == '\n') {
            char ln[56]; int k = 0;
            for (int j = from; j < i && k < 54; j++) ln[k++] = chatlog_buf[j];
            ln[k] = 0;
            if (k > 0) {
                draw_string(cx + 16, y, ln, (ln[0] == '>') ? 0x8895A0 : 0x00E5FF);
                y += 15;
            }
            from = i + 1;
            if (y > cy + win->h - 18) break;
        }
    }
}

static void mem_click(window_t *win, int mx, int my) {
    (void)mx;
    int starts[16];
    int n = mem_sessions(starts, 16);
    if (n == 0) return;
    int idx = (my - 50) / 16;   /* list rows start at window-relative y=50, 16px each */
    if (idx >= 0 && idx < n && idx < 12) { mem_sel = idx; mark_window_dirty(win); }
}

/* No text input in AI Memory yet — selection is by click. ponytail: add
 * scrollback paging keys if a session outgrows the window. */
static void mem_kbd(window_t *win, char c) { (void)win; (void)c; }

/* ================================================================
 *  Progress bar helper
 * ================================================================ */
static void draw_progress_bar(int x, int y, int w, int h, int percent, uint32_t bg, uint32_t fg) {
    draw_rect_alpha(x, y, w, h, bg, 200);
    int fill = (w * percent) / 100;
    if (fill > w) fill = w;
    draw_rect_alpha(x, y, fill, h, fg, 255);
}

/* ================================================================
 *  RECYCLE BIN — window + desktop icon + Empty confirm modal.
 *  The Bin is the real /BIN dir + /BIN/INDEX.TSV managed by
 *  user/recycle_bin.c. INIT holds CAP_FS_WRITE so rb_* traverse the
 *  same SYS_RENAME/SYS_UNLINK path the kernel selftest proved.
 * ================================================================ */
#define BIN_ROW_Y0 56
#define BIN_ROW_H  22

static void bin_collect(void *ctx, const char *binid, const char *origpath) {
    (void)ctx;
    if (bin_num >= BIN_MAX) return;
    int i = 0; for (; binid[i]   && i < 11; i++) bin_ids[bin_num][i]  = binid[i];   bin_ids[bin_num][i]  = 0;
    i = 0;     for (; origpath[i] && i < 95; i++) bin_orig[bin_num][i] = origpath[i]; bin_orig[bin_num][i] = 0;
    bin_num++;
}
static void bin_refresh(void) {
    bin_num = 0;
    int rc = rb_list(bin_collect, 0);   /* fills bin_ids/bin_orig via bin_collect */
    if (rc < 0) bin_num = 0;            /* read error: show empty, never fake rows */
}

/* Basename of an absolute path (last '/'-separated component), for display. */
static const char *bin_basename(const char *p) {
    const char *b = p;
    for (const char *q = p; *q; q++) if (*q == '/') b = q + 1;
    return b;
}

/* Draw the Bin window: one row per item (original name + a Restore button) plus
 * an "Empty Bin" button. Rows/buttons are hit-tested by bin_click at the SAME
 * coordinates. */
static void bin_draw(window_t *win, uint32_t *buf, int pitch) {
    (void)buf; (void)pitch;
    draw_window_frame(win);
    draw_string(win->x + 14, win->y + 34, "Recycle Bin", 0x00FFCC);

    if (bin_num < 0) bin_refresh();

    int max_rows = (win->h - (BIN_ROW_Y0 + 40)) / BIN_ROW_H;
    if (max_rows < 0) max_rows = 0;

    if (bin_num == 0) {
        draw_string(win->x + 20, win->y + BIN_ROW_Y0 + 8, "Bin is empty", 0x8895A0);
    }
    for (int r = 0; r < bin_num && r < max_rows; r++) {
        int ry = win->y + BIN_ROW_Y0 + r * BIN_ROW_H;
        char label[42];
        const char *base = bin_basename(bin_orig[r]);
        int k = 0; for (; base[k] && k < 40; k++) label[k] = base[k]; label[k] = 0;
        draw_string(win->x + 16, ry + 4, label, 0xDDE3EA);
        /* Restore button, right-aligned */
        int bx = win->x + win->w - 84, by = ry;
        draw_rect_alpha(bx, by, 72, 16, 0x1E3A5A, 230);
        draw_rect(bx, by, 72, 1, 0x3388CC);
        draw_string(bx + 10, by + 4, "Restore", 0xBFD8FF);
    }

    /* Empty Bin button (bottom-left, red). Real permanent erase, gated by the
     * Yes/No modal (bin_confirm_empty). */
    int ey = win->y + win->h - 26;
    draw_rect_alpha(win->x + 14, ey, 110, 18, 0x5A1E1E, 235);
    draw_rect(win->x + 14, ey, 110, 1, 0xCC4444);
    draw_string(win->x + 22, ey + 5, "Empty Bin", 0xFFC0C0);

    if (bin_status[0])
        draw_string(win->x + 136, ey + 5, bin_status, 0x8895A0);
}

/* Hit-test the Bin window: per-row Restore buttons + the Empty Bin button.
 * Empty Bin does NOT erase directly — it arms the Yes/No modal (bin_confirm_empty),
 * which the compositor draws top-most and the event loop resolves. */
static void bin_click(window_t *win, int mx, int my) {
    if (bin_num < 0) bin_refresh();
    int max_rows = (win->h - (BIN_ROW_Y0 + 40)) / BIN_ROW_H;
    if (max_rows < 0) max_rows = 0;

    /* Restore buttons (right-aligned, matches bin_draw). mx/my are screen coords. */
    int bx = win->x + win->w - 84;
    for (int r = 0; r < bin_num && r < max_rows; r++) {
        int by = win->y + BIN_ROW_Y0 + r * BIN_ROW_H;
        if (mx >= bx && mx < bx + 72 && my >= by && my < by + 16) {
            int rc = rb_restore(bin_ids[r]);
            if (rc == 0) { bin_num = -1; fm_num_files = -1;
                           u_strcpy(bin_status, "restored"); }
            else         { u_strcpy(bin_status, "restore failed"); }
            mark_window_dirty(win);
            return;
        }
    }

    /* Empty Bin button (bottom-left) → arm the confirm modal. */
    int ey = win->y + win->h - 26;
    if (mx >= win->x + 14 && mx < win->x + 124 && my >= ey && my < ey + 18) {
        bin_confirm_empty = 1;
        mark_all_dirty();
        return;
    }
}

/* Centered Yes/No modal: "SUTRA AI requests approval" (OS change #1 Phase 1b).
 * Drawn top-most; the event loop hit-tests Yes/No on a genuine click before any
 * other modal/window. Yes → ai_send_approval(); No/outside → dismiss (the service
 * then times out and refuses the action). Mirror these coords in the event loop. */
static void draw_ai_approve_confirm(void) {
    int mw = 360, mh = 128;
    int mxp = (SCREEN_W - mw) / 2, myp = (SCREEN_H - mh) / 2;
    draw_rect_alpha(0, 0, SCREEN_W, SCREEN_H, 0x000000, 120);          /* scrim */
    draw_rounded_rect_alpha(mxp, myp, mw, mh, 8, 0x141C28, 250);
    draw_border(mxp, myp, mw, mh, 0x33455A);
    draw_string(mxp + 24, myp + 20, "SUTRA AI requests approval to change the system", 0xFFFFFF);
    draw_string(mxp + 24, myp + 40, ai_approve_desc, 0xC9D4E0);
    draw_string(mxp + 24, myp + 58, "Approve this action?", 0x8895A0);
    /* Yes (green) / No (grey) — coords mirrored by the event loop. */
    draw_rect_alpha(mxp + 50,  myp + 84, 100, 28, 0x1E5A2E, 245);
    draw_border(mxp + 50,  myp + 84, 100, 28, 0x44CC66);
    draw_string(mxp + 90,  myp + 92, "Yes", 0xC0FFC0);
    draw_rect_alpha(mxp + 210, myp + 84, 100, 28, 0x24303F, 245);
    draw_border(mxp + 210, myp + 84, 100, 28, 0x556575);
    draw_string(mxp + 250, myp + 92, "No", 0xDDE3EA);
}

/* Centered Yes/No modal: "Permanently delete all in Bin?". Drawn AFTER the
 * window loop so it is top-most; the event loop hit-tests Yes/No before ctx-menu
 * and window clicks. Yes → rb_empty(); No/outside → dismiss. */
static void draw_bin_confirm(void) {
    int mw = 300, mh = 110;
    int mxp = (SCREEN_W - mw) / 2, myp = (SCREEN_H - mh) / 2;
    draw_rect_alpha(0, 0, SCREEN_W, SCREEN_H, 0x000000, 120);          /* scrim */
    draw_rounded_rect_alpha(mxp, myp, mw, mh, 8, 0x141C28, 250);
    draw_border(mxp, myp, mw, mh, 0x33455A);
    draw_string(mxp + 24, myp + 22, "Permanently delete all in Bin?", 0xFFFFFF);
    draw_string(mxp + 24, myp + 40, "This frees storage and cannot be undone.", 0x8895A0);
    /* Yes (red) / No (grey) — coords mirrored by the event loop. */
    draw_rect_alpha(mxp + 40,  myp + 66, 90, 26, 0x5A1E1E, 245);
    draw_border(mxp + 40,  myp + 66, 90, 26, 0xCC4444);
    draw_string(mxp + 74,  myp + 74, "Yes", 0xFFC0C0);
    draw_rect_alpha(mxp + 170, myp + 66, 90, 26, 0x24303F, 245);
    draw_border(mxp + 170, myp + 66, 90, 26, 0x556575);
    draw_string(mxp + 206, myp + 74, "No", 0xDDE3EA);
}

/* The ONE desktop icon: a trash can drawn inline with draw_rect (no PIL asset).
 * Fixed slot top-left of the wallpaper; double-clicked in the event loop to open
 * w_bin. Kept deliberately simple — a body, a lid, and three "contents" bars. */
#define BIN_ICON_X 28
#define BIN_ICON_Y 56
#define BIN_ICON_W 44
#define BIN_ICON_H 46
static void draw_bin_desktop_icon(void) {
    int x = BIN_ICON_X, y = BIN_ICON_Y;
    /* lid + handle */
    draw_rect(x + 2,  y,      40, 5, 0xC8D2DC);
    draw_rect(x + 15, y - 4,  14, 4, 0xC8D2DC);
    /* can body */
    draw_rect(x + 5,  y + 7,  34, 34, 0x9AA6B2);
    draw_rect(x + 7,  y + 9,  30, 30, 0x2A3540);
    /* ribs */
    draw_rect(x + 13, y + 11, 3, 26, 0x9AA6B2);
    draw_rect(x + 21, y + 11, 3, 26, 0x9AA6B2);
    draw_rect(x + 29, y + 11, 3, 26, 0x9AA6B2);
    draw_string(x - 2, y + 46, "Recycle Bin", 0xE6ECF2);
}

/* ============================ DESKTOP SHELL ============================ */
/* Taskbar: running/minimised app windows shown as buttons in the top bar, so a
 * minimised app stays visible and one click restores it. Rebuilt each frame in
 * draw_shell; the top-bar click handler hit-tests this array. */
#define MAX_TASKBAR 10
static struct { window_t *w; int x, bw; } taskbar_btns[MAX_TASKBAR];
static int taskbar_count = 0;

static void draw_shell(void) {

    /* Wallpaper — "cover" fit to the real framebuffer (whatever resolution
     * VBox/Limine actually gave: 1024x768, 1280x720, ...). Scale uniformly by
     * the LARGER axis ratio so the 1280x720 scene fills the whole screen with
     * NO black border and NO aspect distortion, then center it so the overflow
     * is cropped evenly off both edges. The S + sun + river are authored dead-
     * center in the source, so they stay perfectly centered on any aspect.
     * ponytail: crops the wallpaper's far L/R mountain edges on 4:3 screens;
     * the centered subject is preserved undistorted, which is what matters. */
    int _dw, _dh;
    if ((int)SCREEN_W * WALLPAPER_H >= (int)SCREEN_H * WALLPAPER_W) {
        _dw = (int)SCREEN_W;                                    /* width-limited */
        _dh = (int)((long)SCREEN_W * WALLPAPER_H / WALLPAPER_W);
    } else {
        _dh = (int)SCREEN_H;                                    /* height-limited */
        _dw = (int)((long)SCREEN_H * WALLPAPER_W / WALLPAPER_H);
    }
    draw_bitmap_scaled(((int)SCREEN_W - _dw) / 2, ((int)SCREEN_H - _dh) / 2,
                       _dw, _dh, WALLPAPER_W, WALLPAPER_H,
                       _binary_splash_bgra_start);

    /* The single desktop icon (Recycle Bin). Only this icon lives on the desktop. */
    draw_bin_desktop_icon();

    /* ==== TOP BAR ==== */
    draw_rect_alpha(0, 0, SCREEN_W, 35, 0x0A101C, 230);
    /* SUTRA hex-S wordmark: the exact extracted logo (asset_topbar_sutra_data,
     * 28x28, from user/logo_s.png via scripts/gen_topbar_s.py). Clickable — the
     * top-bar click block hit-tests this region and opens Quick Access (w_qa). */
    draw_bitmap(8, 3, 28, 28, asset_topbar_sutra_data);

    /* Taskbar: one button per running/minimised app (not launchers). A minimised
     * app stays here so you can see it's alive in the background and restore it. */
    taskbar_count = 0;
    int tbx = 44;
    for (window_t *w = win_head; w && taskbar_count < MAX_TASKBAR; w = w->next) {
        if (!w->app_chrome) continue;                       /* skip Quick Access */
        if (!w->is_visible && !w->is_minimized) continue;   /* only running apps */
        int bw = 108;
        if (tbx + bw > (int)SCREEN_W - 190) break;          /* keep clear of the status icons */
        uint32_t bg = w->is_focused ? 0x1E3A52 : 0x121E2B;
        uint32_t fg = w->is_minimized ? 0x8895A0
                      : (w->is_focused ? 0xFFFFFF : 0xBFD0DC);
        draw_rounded_rect_alpha(tbx, 5, bw, 25, 6, bg, 235);
        char t[14]; int k = 0; for (; w->title[k] && k < 13; k++) t[k] = w->title[k]; t[k] = 0;
        draw_string(tbx + 9, 11, t, fg);
        taskbar_btns[taskbar_count].w = w;
        taskbar_btns[taskbar_count].x = tbx;
        taskbar_btns[taskbar_count].bw = bw;
        taskbar_count++;
        tbx += bw + 6;
    }

    /* Right side: system indicators, drawn as tinted glyph masks (statusglyphs.h)
     * so they match the mockup's icon look while the TINT still carries real state.
     * BT and sound have no hardware driver in SUTRA yet (planned as real features
     * in a later milestone), so they stay dimmed grey — never a fabricated
     * connection or volume level. Wi-Fi tints cyan only when the NIC is really up. */
    int ix = SCREEN_W - 170, iy = 9;    /* grouped next to the clock (was -300: big gap) */
    draw_glyph_tinted(ix,        iy, glyph_bt,   0x3A424E);                                     /* no BT controller: honest dim */
    draw_glyph_tinted(ix + 28,   iy, glyph_wifi, (sys_net_state() > 0) ? 0xFFFFFF : 0x3A424E);  /* working -> white */
    draw_glyph_tinted(ix + 56,   iy, glyph_snd,  0x3A424E);                                     /* no audio driver: honest dim */
    draw_glyph_tinted(ix + 84,   iy, glyph_hw,   0xFFFFFF);                                     /* system monitor live -> white */

    /* Clock */
    struct rtc_time current_time;
    sys_rtc_read(&current_time);
    int h = current_time.hour + tz_offset_hours;
    while (h < 0) h += 24;
    while (h >= 24) h -= 24;
    int m = current_time.minute;
    if (time_24hr) {
        char time_str[6] = {
            '0' + (h / 10), '0' + (h % 10), ':',
            '0' + (m / 10), '0' + (m % 10), 0
        };
        draw_string(SCREEN_W - 45, 10, time_str, 0xFFFFFF);
    } else {
        int pm = (h >= 12);
        if (h == 0) h = 12;
        else if (h > 12) h -= 12;
        char time_str[9] = {
            (h >= 10) ? '0' + (h / 10) : ' ', '0' + (h % 10), ':',
            '0' + (m / 10), '0' + (m % 10), ' ', pm ? 'P' : 'A', 'M', 0
        };
        draw_string(SCREEN_W - 70, 10, time_str, 0xFFFFFF);
    }

    /* Clean 1.webp desktop: wallpaper + centered glowing S + top bar only.
     * The bottom dock was removed — every app now launches from the Quick Access
     * panel (top-left S glyph -> w_qa), which carries all nine app tiles, so
     * nothing the dock exposed is orphaned. Hardware Telemetry also stays one
     * click away via the top-bar telemetry glyph -> sysmon_draw. */

    /* ==== WI-FI / NETWORK STATUS POPUP ====
     * Opened by clicking the top-bar Wi-Fi glyph. Shows the REAL network state
     * only — SUTRA has one emulated wired NIC (RTL8139) and no wireless radio,
     * so there is no SSID scan to fake. "Connected" reflects sys_net_state()
     * (rtl8139_present); "available" is honestly empty because there is no
     * Wi-Fi hardware to enumerate.
     * ponytail: static wired-NIC status; a real SSID scan needs a Wi-Fi driver. */
    if (wifi_panel_visible) {
        int pw = 236, ph = 116;
        int px = (int)SCREEN_W - pw - 8, py = 37;
        draw_rounded_rect_alpha(px, py, pw, ph, 10, 0x0A1520, 244);
        draw_border(px, py, pw, ph, 0x334455);
        draw_string(px + 12, py + 10, "Network", 0xFFFFFF);
        int up = (sys_net_state() > 0);
        /* Connected interface */
        draw_string(px + 12, py + 34, "Connected:", 0x8FA6B4);
        draw_rect(px + 14, py + 52, 8, 8, up ? 0x00E5A0 : 0x556270);   /* status dot */
        draw_string(px + 28, py + 50, up ? "Ethernet (RTL8139)" : "None", up ? 0xCFE6F2 : 0x7C8896);
        /* Available (other) networks — none: no Wi-Fi radio */
        draw_string(px + 12, py + 74, "Available:", 0x8FA6B4);
        draw_string(px + 28, py + 92, "No Wi-Fi adapter", 0x7C8896);
    }

    /* ==== CONTEXT MENU ==== */
    if (ctx_menu_visible) {
        int mx = ctx_menu_x, my = ctx_menu_y;
        int mw = 160, mh = 80;
        if (mx + mw > (int)SCREEN_W) mx = SCREEN_W - mw;
        if (my + mh > (int)SCREEN_H) my = SCREEN_H - mh;
        draw_rounded_rect_alpha(mx, my, mw, mh, 8, 0x0A1520, 240);
        draw_border(mx, my, mw, mh, 0x334455);
        draw_string(mx + 10, my + 10, "Refresh", 0xDDDDDD);
        draw_string(mx + 10, my + 30, "Settings", 0xDDDDDD);
        draw_string(mx + 10, my + 50, "About SUTRA OS", 0xDDDDDD);
    }
}

/* ================================================================
 *  Cursor
 * ================================================================ */
/* Classic arrow pointer (the "actual cursor" every desktop shows): white fill
 * with a black outline, hotspot at top-left (0,0). 12 wide x 19 tall bitmap —
 * 'X' outline, 'O' fill, ' '/end-of-row transparent. Rows are ragged; the inner
 * loop stops at the string terminator, so short rows leave the rest transparent. */
static void draw_cursor(int x, int y) {
    static const char *arrow[19] = {
        "X",
        "XX",
        "XOX",
        "XOOX",
        "XOOOX",
        "XOOOOX",
        "XOOOOOX",
        "XOOOOOOX",
        "XOOOOOOOX",
        "XOOOOOOOOX",
        "XOOOOOXXXXX",
        "XOOXOOX",
        "XOX XOOX",
        "XX  XOOX",
        "X    XOOX",
        "     XOOX",
        "      XOOX",
        "      XOOX",
        "       XX",
    };
    for (int cy = 0; cy < 19; cy++) {
        for (int cx = 0; arrow[cy][cx]; cx++) {
            char p = arrow[cy][cx];
            if (p == ' ') continue;
            int px = x + cx, py = y + cy;
            if (px >= 0 && px < (int)fb_info.width && py >= 0 && py < (int)fb_info.height)
                fb_back[py * fb_info.width + px] = (p == 'X') ? 0x000000u : 0xFFFFFFu;
        }
    }
}

/* ================================================================
 *  Boot Screen — continues the kernel's honest progress bar.
 *
 *  The kernel (vga_boot_progress) paints the SAME logo + bar layout + font
 *  during its own init stages and hands off at ~92%. INIT advances it through
 *  real desktop-init milestones (framebuffer mapped, windows built, services
 *  spawned) to 100%, then the main loop composites the real desktop over it.
 *  No timer, no busy-wait — the percentage only moves when a real stage completes.
 * ================================================================ */
#define BOOT_LOGO_W 340
#define BOOT_LOGO_H 440

/* One 8x16 shared-font glyph at integer scale — identical rendering to the
 * kernel's boot_glyph, so the percentage looks the same across the handoff. */
static void boot_glyph_scaled(int dx, int dy, char c, uint32_t color, int scale) {
    if (c < 0) return;
    const uint8_t *g = &font_bitmap[(int)(unsigned char)c][0][0];  /* 16*8 alpha */
    for (int gy = 0; gy < 16; gy++)
        for (int gx = 0; gx < 8; gx++)
            if (g[gy * 8 + gx] >= 128)        /* AA coverage -> threshold for scaled boot text */
                for (int sy = 0; sy < scale; sy++)
                    for (int sx = 0; sx < scale; sx++) {
                        int rx = dx + gx * scale + sx, ry = dy + gy * scale + sy;
                        if (rx >= 0 && rx < (int)fb_info.width && ry >= 0 && ry < (int)fb_info.height)
                            fb_back[ry * fb_info.width + rx] = color;
                    }
}

static void draw_boot_screen(int progress) {
    if (progress < 0) progress = 0;
    if (progress > 100) progress = 100;
    set_clip(0, 0, fb_info.width, fb_info.height);
    draw_rect(0, 0, fb_info.width, fb_info.height, 0x000000);

    int lx = ((int)fb_info.width - BOOT_LOGO_W) / 2;
    draw_bitmap(lx, 55, BOOT_LOGO_W, BOOT_LOGO_H, _binary_bootlogo_bgra_start);

    int bx = ((int)fb_info.width - 460) / 2 - 40;
    int by = 560;
    draw_rect(bx - 2, by - 2, 464, 20, 0x203040);   /* track border */
    draw_rect(bx, by, 460, 16, 0x081018);           /* track fill   */
    int fw = (460 * progress) / 100;
    if (fw > 0) draw_rect(bx, by, fw, 16, 0x00E5FF); /* progress     */

    char buf[5]; int n = 0, t = 0, v = progress; char tmp[4];
    if (v == 0) tmp[t++] = '0';
    while (v > 0) { tmp[t++] = (char)('0' + v % 10); v /= 10; }
    while (t > 0) buf[n++] = tmp[--t];
    buf[n++] = '%'; buf[n] = 0;
    int tx = bx + 460 + 20, ty = by - 8;
    for (int k = 0; k < n; k++)
        boot_glyph_scaled(tx + k * 16, ty, buf[k], 0x00E5FF, 2);

    uint32_t *d = fb_front; uint32_t *s = fb_back;
    for (uint32_t y = 0; y < fb_info.height; y++)
        for (uint32_t x = 0; x < fb_info.width; x++)
            d[y * (fb_info.pitch / 4) + x] = s[y * fb_info.width + x];
}

/* ================================================================
 *  Helper: toggle dock app (open if hidden, focus if visible but not focused, minimize if focused)
 * ================================================================ */
static void dock_toggle(window_t *w) {
    if (!w) return;
    if (!w->is_visible || w->is_minimized) {
        w->is_visible = 1;
        w->is_minimized = 0;
        bring_to_front(w);
        /* Unfocus all others */
        window_t *curr = win_head;
        while (curr) { if (curr != w) curr->is_focused = 0; curr = curr->next; }
        w->is_focused = 1;
    } else if (w->is_focused) {
        /* Already focused — minimize */
        w->is_minimized = 1;
        w->is_visible = 0;
        w->is_focused = 0;
    } else {
        /* Visible but not focused — bring to front */
        window_t *curr = win_head;
        while (curr) { curr->is_focused = 0; curr = curr->next; }
        w->is_focused = 1;
        bring_to_front(w);
    }
    mark_all_dirty();
}

/* Composite one screen rectangle (wallpaper + windows + modal + cursor) into the
 * back buffer and blit just that rectangle to the front buffer. This is the
 * single recomposite primitive: the content-dirty box uses it, and — critically
 * for smooth pointer motion — each cursor move uses it on two CONSTANT-size
 * 12x20 rects (erase old position, paint new) instead of unioning the whole
 * cursor travel into one giant box. That keeps a fast flick from re-scaling the
 * wallpaper across half the screen every frame (the old jank); cursor cost is
 * now independent of how far or how fast the pointer moved, like a HW cursor. */
static void compose_region(int rx1, int ry1, int rx2, int ry2) {
    if (rx1 < 0) rx1 = 0;
    if (ry1 < 0) ry1 = 0;
    if (rx2 > (int)fb_info.width)  rx2 = fb_info.width;
    if (ry2 > (int)fb_info.height) ry2 = fb_info.height;
    if (rx1 >= rx2 || ry1 >= ry2) return;

    set_clip(rx1, ry1, rx2 - rx1, ry2 - ry1);
    draw_shell();

    for (window_t *curr = win_head; curr; curr = curr->next) {
        if (!curr->is_visible || curr->is_minimized) continue;
        int wx1 = curr->x, wy1 = curr->y;
        int wx2 = curr->x + curr->w + 10, wy2 = curr->y + curr->h + 10;
        int ix1 = rx1 > wx1 ? rx1 : wx1;
        int iy1 = ry1 > wy1 ? ry1 : wy1;
        int ix2 = rx2 < wx2 ? rx2 : wx2;
        int iy2 = ry2 < wy2 ? ry2 : wy2;
        if (ix1 < ix2 && iy1 < iy2) {
            set_clip(ix1, iy1, ix2 - ix1, iy2 - iy1);
            curr->draw_cb(curr, fb_back, fb_info.width);
        }
    }

    if (bin_confirm_empty) {
        set_clip(rx1, ry1, rx2 - rx1, ry2 - ry1);
        draw_bin_confirm();
    }

    if (ai_approve_pending) {
        set_clip(rx1, ry1, rx2 - rx1, ry2 - ry1);
        draw_ai_approve_confirm();
    }

    /* Cursor is topmost; skip it entirely when it isn't in this rect (draw_cursor
     * itself writes fb_back directly, unclipped, so the intersection test is what
     * keeps an unrelated content composite from stamping the cursor elsewhere). */
    if (!host_draws_cursor &&
        cursor_x < rx2 && cursor_x + 12 > rx1 && cursor_y < ry2 && cursor_y + 20 > ry1)
        draw_cursor(cursor_x, cursor_y);

    uint32_t *d = fb_front, *s = fb_back;
    for (int y = ry1; y < ry2; y++)
        for (int x = rx1; x < rx2; x++)
            d[y * (fb_info.pitch / 4) + x] = s[y * fb_info.width + x];
}

/* ================================================================
 *  MAIN
 * ================================================================ */
void _start(void) {
    if (sys_get_fb_info(&fb_info) != 0) sys_exit(1);
    if (fb_info.width < 800 || fb_info.height < 600 || fb_info.bpp != 32) sys_exit(3);

    /* Accept the host's actual framebuffer dimensions and only cap them to a
     * generous desktop ceiling. The previous hard-coded 1920x1080 clamp was the
     * reason larger displays were effectively scaled down or cropped. */
    if (fb_info.width > MAX_FB_WIDTH) fb_info.width = MAX_FB_WIDTH;
    if (fb_info.height > MAX_FB_HEIGHT) fb_info.height = MAX_FB_HEIGHT;
    /* If the host draws the hardware cursor, suppress our software one. */
    host_draws_cursor = sys_host_cursor();

    uint64_t map = sys_mmap_fb();
    if (map == 0 || map == (uint64_t)-1) sys_exit(2);
    fb_front = (uint32_t *)map;
    clip_w = fb_info.width;
    clip_h = fb_info.height;
    dirty_x1 = fb_info.width;
    dirty_y1 = fb_info.height;

    set_clip(0, 0, fb_info.width, fb_info.height);
    /* Continue the kernel's boot screen (it handed off at ~92%). Real milestones
     * only — no timer, no delay. First INIT-side step: the framebuffer is now
     * mapped into ring 3 and desktop init is starting. */
    draw_boot_screen(93);

    /* Create windows — assign to GLOBALS (NOT local shadows!) */
    w_sys  = create_window(200, 60, 350, 320, "Hardware Telemetry", sysmon_draw, 0, 0);
    /* Recording layout: keep the two real AI surfaces side-by-side at the common
     * 1024x768 VBox mode while retaining usable minimum widths on smaller modes. */
    int demo_term_w = (SCREEN_W >= 1100) ? 460 : (SCREEN_W >= 900 ? 420 : 340);
    int demo_chat_w;
    if (SCREEN_W >= 1400) {
        demo_chat_w = 760;  /* keep a host-sized recording readable, not stretched */
    } else {
        demo_chat_w = (int)SCREEN_W - demo_term_w - 26 - 48;
        if (demo_chat_w < 360) demo_chat_w = 360;
    }
    int demo_pair_w = demo_term_w + 26 + demo_chat_w;
    int demo_pair_x = (int)SCREEN_W > demo_pair_w + 48
                    ? ((int)SCREEN_W - demo_pair_w) / 2 : 24;
    int demo_term_x = demo_pair_x;
    int demo_chat_x = demo_term_x + demo_term_w + 26;
    w_term = create_window(demo_term_x, 150, demo_term_w, 330, "sutra-shell", terminal_draw, terminal_kbd, 0);
    w_fm   = create_window(250, 100, 400, 350, "Files", fm_draw, 0, fm_click);
    w_code = create_window(350, 150, 480, 380, "Sutra Studio", codestudio_draw, codestudio_kbd, codestudio_click);
    w_set  = create_window(400, 120, 360, 480, "Settings", settings_draw, 0, settings_click);
    w_cap  = create_window(300, 120, 450, 320, "Capabilities", cap_draw, 0, 0);
    w_ai   = create_window(demo_chat_x, 70, demo_chat_w, 520, "Chats", ai_draw, ai_kbd, ai_click);
    w_apps = create_window(330, 120, 360, 300, "Apps", apps_draw, 0, apps_click);
    /* Quick Access (top-left S) + AI Memory (a Quick Access tile). Both start
     * hidden; create_window already zeroes is_visible. */
    w_qa   = create_window(10, 42, 232, 408, "Quick Access", qa_draw, 0, qa_click);
    w_qa->app_chrome = 0;   /* launcher panel: no window controls (controls are for apps only) */
    w_mem  = create_window(300, 90, 430, 360, "AI Memory", mem_draw, mem_kbd, mem_click);
    w_bin  = create_window(300, 110, 420, 320, "Recycle Bin", bin_draw, 0, bin_click);

    /* Developer-preview first frame: keep the two real AI surfaces visible so a
     * recording can show Chat and sutra-shell using the same guest service. The
     * wallpaper remains visible around them, and the user can still minimize or
     * close either window normally. Chat receives focus so its prompt is ready. */
    w_term->is_visible = 1;
    w_term->is_focused = 0;
    w_ai->is_visible = 1;
    w_ai->is_focused = 1;
    term_print("SUTRA OS Desktop initialized.");
    term_print("Type commands or use the dock.");
    draw_boot_screen(96);   /* window manager + apps constructed */

    int64_t _r; __asm__ volatile("int $0x80" : "=a"(_r) : "a"(1), "D"(1), "S"("INIT DONE\n"), "d"(10));

    /* Ring-3 SYS_MKDIR proof: this is the ONE path the kernel self-test cannot
     * cover, because that runs in kernel context (no process => capability gate is
     * skipped). Here INIT is a real ring-3 process holding CAP_ALL, so the syscall
     * genuinely traverses int 0x80 -> dispatch -> cap_required_for_syscall(46) ->
     * vfs_mkdir. Log the rc as a machine-parsed marker; the integration harness then
     * reads the raw disk image back and confirms /UITEST physically exists. rc==0 is
     * the only success. */
    {
        int64_t mrc = sys_mkdir("/UITEST");
        const char *tag = (mrc == 0) ? "[uitest] ring3 SYS_MKDIR /UITEST rc=0\n"
                                     : "[uitest] ring3 SYS_MKDIR /UITEST rc!=0\n";
        int64_t _m; int tl = 0; while (tag[tl]) tl++;
        __asm__ volatile("int $0x80" : "=a"(_m) : "a"(1), "D"(1), "S"(tag), "d"(tl) : "memory");
    }

    /* Spawn the AI service so it runs under its POLICY caps
     * (policy_caps_for_path("/AI_SVC.ELF")), never the desktop's CAP_ALL. The
     * SUTRA AI panel talks to it over CH_AI_REQ/CH_AI_RES; every model-derived
     * action is decided there, behind the AST and the kernel capability gate. A
     * failure to spawn is non-fatal to the desktop — the panel just reports the
     * service is unreachable when a prompt is sent. */
    ai_ipc_reasm_init(&ai_res_reasm);
    int ai_pid = tool_exec("/AI_SVC.ELF");
    if (ai_pid > 0) {
        ai_service_started = 1;
        term_print("   guest AI service started; Chat + Terminal share IPC");
    } else {
        ai_print("SUTRA AI: service not present (/AI_SVC.ELF)");
        term_print("   guest AI service unavailable (/AI_SVC.ELF)");
    }
    mark_all_dirty();
    draw_boot_screen(99);   /* AI service launch attempted (non-fatal either way) */

    mark_all_dirty();

    /* Ready: 100% frame, then the main loop composites the real desktop over it. */
    draw_boot_screen(100);

    uint64_t last_idle_refresh_ms = 0;  /* drives the idle-time clock/telemetry refresh */
    uint64_t last_display_poll_ms = sys_uptime_ms();
    int display_resize_error_reported = 0;

    while (1) {
        uint64_t display_now_ms = sys_uptime_ms();
        if (display_now_ms - last_display_poll_ms >= 250) {
            last_display_poll_ms = display_now_ms;
            int host_cursor_now = sys_host_cursor();
            if (host_cursor_now != host_draws_cursor) {
                host_draws_cursor = host_cursor_now;
                mark_all_dirty();
            }
            int display_rc = sys_display_poll();
            if (display_rc > 0) {
                int refresh_rc = desktop_refresh_display();
                if (refresh_rc > 0) {
                    display_resize_error_reported = 0;
                } else if (refresh_rc < 0 && !display_resize_error_reported) {
                    term_print("Display resized, but updated geometry could not be read.");
                    if (w_term && w_term->is_visible) mark_window_dirty(w_term);
                    display_resize_error_reported = 1;
                }
            } else if (display_rc < 0 && !display_resize_error_reported) {
                term_print("Automatic display resize failed; see the serial log.");
                if (w_term && w_term->is_visible) mark_window_dirty(w_term);
                display_resize_error_reported = 1;
            } else if (display_rc == 0) {
                display_resize_error_reported = 0;
            }
        }

        /* Content-dirty region (windows, shell, text, modals). Cursor motion is
         * NOT folded in here — it is composited separately below so a fast pointer
         * sweep never inflates this box into a full-screen wallpaper rescale. */
        if (dirty_x1 < dirty_x2 && dirty_y1 < dirty_y2) {
            compose_region(dirty_x1, dirty_y1, dirty_x2, dirty_y2);
            dirty_x1 = fb_info.width; dirty_y1 = fb_info.height; dirty_x2 = 0; dirty_y2 = 0;
        }

        /* Cursor move: erase the old 12x20 rect (repaint background+windows there)
         * and paint the new one. Two constant-size composites regardless of travel
         * distance — this is what makes seamless motion smooth. */
        if (!host_draws_cursor && (cursor_x != old_cursor_x || cursor_y != old_cursor_y)) {
            compose_region(old_cursor_x, old_cursor_y, old_cursor_x + 12, old_cursor_y + 20);
            compose_region(cursor_x, cursor_y, cursor_x + 12, cursor_y + 20);
            old_cursor_x = cursor_x; old_cursor_y = cursor_y;
        }

        /* Event loop — drain every queued input in one batch, then redraw ONCE at
         * the top of the next iteration. Coalescing consecutive mouse-move/drag
         * events into a single frame is what makes dragging smooth: 20 queued moves
         * cost one recomposite at the final position, not 20 full redraws (each of
         * which re-scales the wallpaper behind the window). Capped at 64 so a
         * continuous motion flood still lets the compositor draw a frame. */
        struct gui_event ev;
        int processed = 0;
        while (processed < 64 && sys_read_event(&ev) == 1) {
            processed++;
            stat_events++;
            ui_events++;

            if (ev.type == 1 || ev.type == 3) {
                /* ---- MOUSE EVENT (type 1 = relative PS/2; type 3 = absolute:
                 *      VMMouse backdoor on QEMU, or VBox VMMDev pointer) ----
                 * Everything below the position derivation is shared: buttons (flags),
                 * scroll (data3 high 16), drag/resize/click hit-testing. Only HOW we get
                 * nx/ny differs, so the two device modes converge here. */
                uint32_t flags = ev.data1;
                int scroll_z = (int16_t)(ev.data3 >> 16);
                int nx, ny;
                if (ev.type == 3) {
                    /* Absolute: data2=absX (0..65535), data3 low16=absY. Scale to the
                     * framebuffer so the guest cursor sits exactly where the host
                     * pointer is — seamless, no capture. */
                    uint32_t ax = ev.data2 & 0xFFFF;
                    uint32_t ay = ev.data3 & 0xFFFF;
                    nx = (int)((ax * (uint32_t)fb_info.width) / 65536u);
                    ny = (int)((ay * (uint32_t)fb_info.height) / 65536u);
                } else {
                    /* Relative: data2=dx, data3 low byte=dy (kernel packs scroll-Z in
                     * the high 16 bits either way). */
                    int dx = (int8_t)ev.data2;
                    int dy = (int8_t)(ev.data3 & 0xFF);
                    nx = cursor_x + dx;
                    ny = cursor_y - dy;
                }
                if (nx < 0) nx = 0;
                if (nx >= (int)fb_info.width) nx = fb_info.width - 1;
                if (ny < 0) ny = 0;
                if (ny >= (int)fb_info.height) ny = fb_info.height - 1;

                /* Cursor rects are composited separately in the render section
                 * (constant-cost), so motion is NOT marked into the content box. */
                cursor_x = nx;
                cursor_y = ny;

                /* Dragging (only once the pointer has moved past DRAG_THRESH, so a
                 * stationary click / double-click does not start a move). */
                if (drag_win) {
                    if (!drag_active) {
                        int ddx = cursor_x - drag_start_x, ddy = cursor_y - drag_start_y;
                        if (ddx * ddx + ddy * ddy > DRAG_THRESH * DRAG_THRESH) drag_active = 1;
                    }
                    if (drag_active) {
                        mark_window_dirty(drag_win);
                        int wnx = cursor_x - drag_off_x;
                        int wny = cursor_y - drag_off_y;
                        if (wnx < -drag_win->w + 40) wnx = -drag_win->w + 40;
                        if (wnx > (int)SCREEN_W - 40) wnx = SCREEN_W - 40;
                        if (wny < 35) wny = 35;
                        if (wny > (int)SCREEN_H - 40) wny = SCREEN_H - 40;
                        drag_win->x = wnx;
                        drag_win->y = wny;
                        if (drag_win->is_maximized) drag_win->is_maximized = 0;
                        mark_window_dirty(drag_win);
                    }
                }

                /* Resizing (bottom-right corner) */
                if (resize_win) {
                    mark_window_dirty(resize_win);
                    int nw = cursor_x - resize_win->x;
                    int nh = cursor_y - resize_win->y;
                    if (nw < WIN_MIN_W) nw = WIN_MIN_W;
                    if (nh < WIN_MIN_H) nh = WIN_MIN_H;
                    if (resize_win->x + nw > (int)SCREEN_W) nw = SCREEN_W - resize_win->x;
                    if (resize_win->y + nh > (int)SCREEN_H) nh = SCREEN_H - resize_win->y;
                    resize_win->w = nw;
                    resize_win->h = nh;
                    if (resize_win->is_maximized) resize_win->is_maximized = 0;
                    mark_window_dirty(resize_win);
                }

                /* Scroll wheel: adjust scroll_offset of the topmost window under
                 * the cursor. Wheel-up (scroll_z > 0) scrolls content up. */
                if (scroll_z != 0) {
                    window_t *sc = 0, *cw = win_head;
                    while (cw) {
                        if (cw->is_visible && !cw->is_minimized &&
                            cursor_x >= cw->x && cursor_x < cw->x + cw->w &&
                            cursor_y >= cw->y && cursor_y < cw->y + cw->h)
                            sc = cw; /* last match = topmost in z-order */
                        cw = cw->next;
                    }
                    if (sc) {
                        if (sc == w_fm) {
                            fm_scroll -= scroll_z * 28;         /* Files grid: pixels per notch */
                            if (fm_scroll < 0) fm_scroll = 0;
                        } else if (sc == w_ai) {
                            sc->scroll_offset -= scroll_z * 3;
                            int max_offset = ai_scroll_max_offset(sc);
                            if (sc->scroll_offset < -max_offset)
                                sc->scroll_offset = -max_offset;
                            if (sc->scroll_offset > 0)
                                sc->scroll_offset = 0;
                        } else {
                            sc->scroll_offset -= scroll_z * 3; /* 3 lines per notch */
                            if (sc->scroll_offset < 0) sc->scroll_offset = 0;
                        }
                        mark_window_dirty(sc);
                    }
                }

                int left_down = flags & 1;
                int right_down = flags & 2;

                /* Right-click: context menu */
                if (right_down && !ctx_menu_visible) {
                    ctx_menu_visible = 1;
                    ctx_menu_x = cursor_x;
                    ctx_menu_y = cursor_y;
                    mark_all_dirty();
                }

                if (left_down && !cursor_down) {
                    cursor_down = 1;

                    /* Wi-Fi status popup: any click that is not the glyph itself
                     * or inside the panel dismisses it. */
                    if (wifi_panel_visible) {
                        int on_glyph = (cursor_y < 35 &&
                                        cursor_x >= (int)SCREEN_W - 146 &&
                                        cursor_x <= (int)SCREEN_W - 118);
                        int pw = 236, ph = 116, ppx = (int)SCREEN_W - pw - 8, ppy = 37;
                        int in_panel = (cursor_x >= ppx && cursor_x < ppx + pw &&
                                        cursor_y >= ppy && cursor_y < ppy + ph);
                        if (!on_glyph && !in_panel) { wifi_panel_visible = 0; mark_all_dirty(); }
                    }

                    /* ==== AI APPROVAL MODAL (OS change #1 Phase 1b: top-most) ====
                     * This click is a GENUINE hardware event (sys_read_event), the
                     * whole point — a ring-3 process cannot forge it. Yes relays an
                     * APPROVAL to the service bound to the proposal's seq+opcode; No
                     * or any other spot sends nothing, so the service denies it. */
                    if (ai_approve_pending) {
                        int mw = 360, mh = 128;
                        int mxp = (SCREEN_W - mw) / 2, myp = (SCREEN_H - mh) / 2;
                        if (cursor_y >= myp + 84 && cursor_y < myp + 112 &&
                            cursor_x >= mxp + 50 && cursor_x < mxp + 150) {
                            /* Yes → relay the human's approval. */
                            (void)ai_send_approval(ai_approve_seq, ai_approve_opcode);
                        }
                        /* No or elsewhere → relay nothing; the action is refused. */
                        ai_approve_pending = 0;
                        mark_all_dirty();
                        goto event_done;
                    }

                    /* ==== BIN CONFIRM MODAL (top-most: resolve before anything) ==== */
                    if (bin_confirm_empty) {
                        int mw = 300, mh = 110;
                        int mxp = (SCREEN_W - mw) / 2, myp = (SCREEN_H - mh) / 2;
                        if (cursor_y >= myp + 66 && cursor_y < myp + 92) {
                            if (cursor_x >= mxp + 40 && cursor_x < mxp + 130) {
                                /* Yes → real permanent erase, frees clusters. */
                                int rc = rb_empty();
                                bin_num = -1; fm_num_files = -1;
                                u_strcpy(bin_status, rc >= 0 ? "emptied" : "empty failed");
                            }
                            /* No or elsewhere → dismiss, delete nothing. */
                        }
                        bin_confirm_empty = 0;
                        mark_all_dirty();
                        goto event_done;
                    }

                    /* Dismiss context menu on click */
                    if (ctx_menu_visible) {
                        /* Check if clicking inside context menu */
                        int mx = ctx_menu_x, my_m = ctx_menu_y;
                        if (cursor_x >= mx && cursor_x <= mx + 160 && cursor_y >= my_m && cursor_y <= my_m + 80) {
                            int rel_y = cursor_y - my_m;
                            if (rel_y >= 10 && rel_y <= 25) {
                                /* Refresh */
                                fm_num_files = -1; ps_cache_stale = 1;
                            } else if (rel_y >= 30 && rel_y <= 45) {
                                /* Settings */
                                dock_toggle(w_set);
                            }
                            /* About: just dismiss */
                        }
                        ctx_menu_visible = 0;
                        mark_all_dirty();
                        goto event_done;
                    }

                    /* ==== TOP BAR CLICKS ==== */
                    if (cursor_y < 35) {
                        /* Taskbar buttons: restore/toggle the clicked running app. */
                        int tb_hit = -1;
                        for (int t = 0; t < taskbar_count; t++)
                            if (cursor_x >= taskbar_btns[t].x &&
                                cursor_x < taskbar_btns[t].x + taskbar_btns[t].bw) { tb_hit = t; break; }
                        if (tb_hit >= 0) {
                            dock_toggle(taskbar_btns[tb_hit].w);
                        }
                        /* S glyph (drawn at x8..36) opens the Quick Access panel. */
                        else if (cursor_x >= 6 && cursor_x <= 40) {
                            dock_toggle(w_qa);
                        }
                        /* Clock toggle (12/24h) */
                        else if (cursor_x >= (int)SCREEN_W - 70) {
                            time_24hr = !time_24hr;
                            mark_all_dirty();
                        }
                        /* HW telemetry glyph (drawn at ix+84 = SCREEN_W-216) opens
                         * the Hardware Telemetry window. */
                        else if (cursor_x >= (int)SCREEN_W - 90 && cursor_x <= (int)SCREEN_W - 62) {
                            dock_toggle(w_sys);
                        }
                        /* Wi-Fi glyph (drawn at ix+28 = SCREEN_W-272) toggles the
                         * network status popup. */
                        else if (cursor_x >= (int)SCREEN_W - 146 && cursor_x <= (int)SCREEN_W - 118) {
                            wifi_panel_visible = !wifi_panel_visible;
                            mark_all_dirty();
                        }
                        /* BT / SND are unavailable (no driver yet) — no action. */
                        goto event_done;
                    }

                    /* ==== WINDOW CLICKS ==== */
                    {
                        window_t *hit = 0;
                        window_t *curr = win_head;
                        while (curr) {
                            if (curr->is_focused) { curr->is_focused = 0; mark_window_dirty(curr); }
                            if (curr->is_visible && !curr->is_minimized &&
                                cursor_x >= curr->x && cursor_x < curr->x + curr->w &&
                                cursor_y >= curr->y && cursor_y < curr->y + curr->h)
                                hit = curr;
                            curr = curr->next;
                        }
                        if (hit) {
                            for (window_t *w = win_head; w; w = w->next) w->is_focused = 0;
                            hit->is_focused = 1;
                            bring_to_front(hit);
                            int rel_x = cursor_x - hit->x;
                            int rel_y = cursor_y - hit->y;
                            /* App window controls on the RIGHT (minimise /
                             * maximise / close). Launchers (app_chrome==0) have
                             * none, so their whole title bar is drag. */
                            if (hit->app_chrome && rel_y >= 6 && rel_y <= 22 &&
                                rel_x >= hit->w - 68 && rel_x <= hit->w - 6) {
                                if (rel_x >= hit->w - 24) {              /* close */
                                    hit->is_focused = 0; hit->is_visible = 0;
                                    mark_all_dirty();
                                } else if (rel_x >= hit->w - 46) {       /* maximise/restore */
                                    toggle_maximize(hit);
                                } else {                                 /* minimise */
                                    hit->is_minimized = 1; hit->is_visible = 0;
                                    hit->is_focused = 0;
                                    mark_all_dirty();
                                }
                            }
                            /* Title bar drag / double-click to maximize */
                            else if (rel_y < 28) {
                                if (last_click_win == hit &&
                                    ui_events - last_click_tick <= DBLCLICK_TICKS) {
                                    toggle_maximize(hit);
                                    last_click_win = 0;
                                } else {
                                    drag_win = hit;
                                    drag_off_x = cursor_x - hit->x;
                                    drag_off_y = cursor_y - hit->y;
                                    drag_start_x = cursor_x; drag_start_y = cursor_y;
                                    drag_active = 0;
                                    last_click_win = hit;
                                    last_click_tick = ui_events;
                                }
                            }
                            /* Resize grip: bottom-right corner (~14px), when not
                             * maximized. Checked before content so the corner
                             * always resizes rather than clicking through. */
                            else if (!hit->is_maximized &&
                                     rel_x >= hit->w - 14 && rel_y >= hit->h - 14) {
                                resize_win = hit;
                            }
                            /* Content click */
                            else if (hit->click_cb) {
                                hit->click_cb(hit, rel_x, rel_y);
                            }
                        }
                        else {
                            /* No window hit → desktop. The one desktop icon is the
                             * Recycle Bin; double-click opens w_bin. */
                            if (cursor_x >= BIN_ICON_X - 4 && cursor_x < BIN_ICON_X + BIN_ICON_W &&
                                cursor_y >= BIN_ICON_Y - 6 && cursor_y < BIN_ICON_Y + BIN_ICON_H + 12) {
                                if (last_bin_click &&
                                    ui_events - last_bin_click <= DBLCLICK_TICKS) {
                                    last_bin_click = 0;
                                    bin_num = -1;           /* re-list on open */
                                    dock_toggle(w_bin);
                                } else {
                                    last_bin_click = ui_events;
                                }
                            }
                        }
                    }
                } else if (!left_down && cursor_down) {
                    cursor_down = 0;
                    drag_win = 0;
                    drag_active = 0;
                    resize_win = 0;
                }

                event_done:

                /* Periodic refresh */
                if (ui_events % 50 == 0) {
                    ps_cache_stale = 1;
                    mark_dirty(0, 0, SCREEN_W, 35); /* top bar (clock) */
                    if (w_sys && w_sys->is_visible) mark_window_dirty(w_sys); /* live telemetry */
                    if (w_cap && w_cap->is_visible) mark_window_dirty(w_cap);
                    if (w_fm && w_fm->is_visible) { fm_num_files = -1; mark_window_dirty(w_fm); }
                }

            } else if (ev.type == 2) {
                /* ---- KEYBOARD EVENT ---- */
                uint32_t scancode = ev.data1;
                char c = (char)ev.data2;
                uint32_t modifiers = ev.data3;

                /* Track Alt state */
                alt_held = (modifiers & MOD_ALT) ? 1 : 0;

                /* Key release events (scancode & 0x80) */
                if (scancode & 0x80) goto kbd_done;

                /* Alt+Tab: cycle windows */
                if ((modifiers & MOD_ALT) && scancode == SC_TAB) {
                    cycle_window_focus();
                    goto kbd_done;
                }

                /* Alt+F4: close focused window */
                if ((modifiers & MOD_ALT) && scancode == SC_F4) {
                    if (win_tail && win_tail->is_visible && win_tail->is_focused) {
                        win_tail->is_visible = 0;
                        win_tail->is_focused = 0;
                        mark_all_dirty();
                    }
                    goto kbd_done;
                }

                /* Escape: dismiss context menu */
                if (scancode == SC_ESC) {
                    if (ctx_menu_visible) { ctx_menu_visible = 0; mark_all_dirty(); }
                    goto kbd_done;
                }

                /* Regular character input to the focused window. Deliver to the
                 * window that actually holds focus, not win_tail — clicking the
                 * AI terminal (or any window) focuses it without making it the
                 * list tail, so keying win_tail dropped the user's typing. */
                if (c) {
                    window_t *f = 0;
                    for (window_t *w = win_head; w; w = w->next)
                        if (w->is_visible && w->is_focused) f = w;
                    if (f && f->kbd_cb) f->kbd_cb(f, c);
                }

                kbd_done: ;
            }
        }
        if (!processed) {
            /* Idle: no input this round. Drain any AI service reply (non-blocking)
             * so a RESULT/ERROR from /AI_SVC.ELF lands in the panel without freezing
             * the loop, then yield. */
            ai_drain_replies();
            /* Time-based refresh so the clock advances and the CPU-load graph
             * animates even with zero input events (the ui_events%50 path only
             * fires while the mouse is moving). ~500ms cadence. */
            uint64_t now_ms = sys_uptime_ms();
            if (now_ms - last_idle_refresh_ms >= 500) {
                last_idle_refresh_ms = now_ms;
                ps_cache_stale = 1;
                mark_dirty(0, 0, SCREEN_W, 35);           /* top bar (clock) */
                if (w_sys && w_sys->is_visible) mark_window_dirty(w_sys); /* live telemetry */
                g_caret_blink = !g_caret_blink;           /* blink the chat input caret */
                if (w_ai && w_ai->is_visible && w_ai->is_focused) mark_window_dirty(w_ai);
                if (w_term && w_term->is_visible && w_term->is_focused && term_ai_pending)
                    mark_window_dirty(w_term);
            }
            stat_yields++;
            sys_yield();
        }
    }
}
