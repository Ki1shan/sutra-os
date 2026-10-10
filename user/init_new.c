#include "gui.h"
#include "font_data.h"
#include "sutra.h"
#include "sutra.c"

#define MAX_WINDOWS 16
#define SCREEN_W fb_info.width
#define SCREEN_H fb_info.height

struct proc_stat_rec {
    uint64_t pid;
    uint64_t ticks;
    uint64_t caps;
    uint64_t threads_live;
    uint32_t state;
    uint32_t threads_total;
    char     name[24];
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

typedef struct window {
    int id;
    int x, y, w, h;
    char title[64];
    int is_visible;
    int is_focused;
    void (*draw_cb)(struct window *win, uint32_t *buf, int pitch);
    void (*kbd_cb)(struct window *win, char c);
    void (*click_cb)(struct window *win, int mx, int my);
    struct window *next;
    char text_buf[4096];
    int text_len;
} window_t;

extern const uint8_t _binary_bg_wallpaper_bgra_start[];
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
static window_t *drag_win = 0;
static int drag_off_x = 0;
static int drag_off_y = 0;

static int clip_x = 0, clip_y = 0, clip_w = 1280, clip_h = 720;
static uint64_t ui_events = 0;
static int theme_alpha = 240;

static int dirty_x1 = 1280, dirty_y1 = 720, dirty_x2 = 0, dirty_y2 = 0;

// Instrumentation
static uint64_t stat_dirty_pixels = 0;
static uint64_t stat_full_redraws = 0;
static uint64_t stat_events = 0;
static uint64_t stat_yields = 0;

static void mark_dirty(int x, int y, int w, int h) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (w <= 0 || h <= 0) return;
    if (x + w > fb_info.width) w = fb_info.width - x;
    if (y + h > fb_info.height) h = fb_info.height - y;
    if (w <= 0 || h <= 0) return;
    if (x < dirty_x1) dirty_x1 = x;
    if (y < dirty_y1) dirty_y1 = y;
    if (x + w > dirty_x2) dirty_x2 = x + w;
    if (y + h > dirty_y2) dirty_y2 = y + h;
}
static void mark_window_dirty(window_t *win) {
    mark_dirty(win->x, win->y, win->w + 10, win->h + 10); // +10 for shadow
}
static void mark_all_dirty(void) {
    dirty_x1 = 0; dirty_y1 = 0; dirty_x2 = fb_info.width; dirty_y2 = fb_info.height;
}

static void set_clip(int x, int y, int w, int h) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > fb_info.width) w = fb_info.width - x;
    if (y + h > fb_info.height) h = fb_info.height - y;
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
    for (int y = cy1; y < cy2; y++) {
        for (int x = cx1; x < cx2; x++) {
            fb_back[y * fb_info.width + x] = color;
        }
    }
}


static void draw_rounded_rect_alpha(int dx, int dy, int w, int h, int radius, uint32_t color, uint8_t a) {
    if (w <= 0 || h <= 0) return;
    int cx1 = clip_x > dx ? clip_x : dx;
    int cy1 = clip_y > dy ? clip_y : dy;
    int cx2 = (clip_x + clip_w) < (dx + w) ? (clip_x + clip_w) : (dx + w);
    int cy2 = (clip_y + clip_h) < (dy + h) ? (clip_y + clip_h) : (dy + h);
    
    uint32_t a32 = a;
    uint32_t r = (color >> 16) & 0xFF;
    uint32_t g = (color >> 8) & 0xFF;
    uint32_t b = color & 0xFF;
    
    for (int y = cy1; y < cy2; y++) {
        for (int x = cx1; x < cx2; x++) {
            // Check corners
            int is_corner = 0;
            int dx_c = 0, dy_c = 0;
            if (x < dx + radius && y < dy + radius) { dx_c = dx + radius - x; dy_c = dy + radius - y; is_corner = 1; }
            else if (x > dx + w - 1 - radius && y < dy + radius) { dx_c = x - (dx + w - 1 - radius); dy_c = dy + radius - y; is_corner = 1; }
            else if (x < dx + radius && y > dy + h - 1 - radius) { dx_c = dx + radius - x; dy_c = y - (dy + h - 1 - radius); is_corner = 1; }
            else if (x > dx + w - 1 - radius && y > dy + h - 1 - radius) { dx_c = x - (dx + w - 1 - radius); dy_c = y - (dy + h - 1 - radius); is_corner = 1; }
            
            if (is_corner && (dx_c*dx_c + dy_c*dy_c > radius*radius)) continue;
            
            if (a == 255) {
                fb_back[y * fb_info.width + x] = color;
            } else {
                uint32_t bg = fb_back[y * fb_info.width + x];
                uint32_t bg_b = bg & 0xFF;
                uint32_t bg_g = (bg >> 8) & 0xFF;
                uint32_t bg_r = (bg >> 16) & 0xFF;
                uint32_t out_r = (r * a32 + bg_r * (255 - a32)) / 255;
                uint32_t out_g = (g * a32 + bg_g * (255 - a32)) / 255;
                uint32_t out_b = (b * a32 + bg_b * (255 - a32)) / 255;
                fb_back[y * fb_info.width + x] = (out_r << 16) | (out_g << 8) | out_b;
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
    uint32_t r = (color >> 16) & 0xFF;
    uint32_t g = (color >> 8) & 0xFF;
    uint32_t b = color & 0xFF;
    for (int y = cy1; y < cy2; y++) {
        for (int x = cx1; x < cx2; x++) {
            uint32_t bg = fb_back[y * fb_info.width + x];
            uint32_t bg_b = bg & 0xFF;
            uint32_t bg_g = (bg >> 8) & 0xFF;
            uint32_t bg_r = (bg >> 16) & 0xFF;
            uint32_t out_r = (r * a32 + bg_r * (255 - a32)) / 255;
            uint32_t out_g = (g * a32 + bg_g * (255 - a32)) / 255;
            uint32_t out_b = (b * a32 + bg_b * (255 - a32)) / 255;
            fb_back[y * fb_info.width + x] = (out_r << 16) | (out_g << 8) | out_b;
        }
    }
}

static void draw_char(int dx, int dy, char c, uint32_t color) {
    if (c < 32 || c > 126) return;
    const uint8_t *glyph = font_bitmap[(int)c];
    for (int y = 0; y < 16; y++) {
        int ry = dy + y;
        if (ry < clip_y || ry >= clip_y + clip_h) continue;
        for (int x = 0; x < 8; x++) {
            int rx = dx + x;
            if (rx < clip_x || rx >= clip_x + clip_w) continue;
            if (glyph[y] & (1 << (7 - x))) fb_back[ry * fb_info.width + rx] = color;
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
            int sx = x - dx;
            int sy = y - dy;
            int s_idx = (sy * w + sx) * 4;
            uint32_t b = src[s_idx]; uint32_t g = src[s_idx+1]; uint32_t r = src[s_idx+2]; uint32_t a = src[s_idx+3];
            if (a == 0) continue;
            if (a == 255) {
                fb_back[y * fb_info.width + x] = (r << 16) | (g << 8) | b;
            } else {
                uint32_t bg = fb_back[y * fb_info.width + x];
                uint32_t bg_b = bg & 0xFF; uint32_t bg_g = (bg >> 8) & 0xFF; uint32_t bg_r = (bg >> 16) & 0xFF;
                uint32_t out_r = (r * a + bg_r * (255 - a)) / 255;
                uint32_t out_g = (g * a + bg_g * (255 - a)) / 255;
                uint32_t out_b = (b * a + bg_b * (255 - a)) / 255;
                fb_back[y * fb_info.width + x] = (out_r << 16) | (out_g << 8) | out_b;
            }
        }
    }
}
static void draw_border(int dx, int dy, int w, int h, uint32_t color) {
    draw_rect(dx, dy, w, 1, color); draw_rect(dx, dy+h-1, w, 1, color);
    draw_rect(dx, dy, 1, h, color); draw_rect(dx+w-1, dy, 1, h, color);
}

static void u_itoa(uint64_t v, char *out) {
    int n=0; if (v==0) out[n++]='0';
    while(v>0) { out[n++]='0'+(v%10); v/=10; }
    out[n]=0;
    for(int j=0; j<n/2; j++) { char t=out[j]; out[j]=out[n-1-j]; out[n-1-j]=t; }
}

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
    mark_window_dirty(win); // Safely redraw its new position.
}

window_t *create_window(int x, int y, int w, int h, const char *title, void (*draw_cb)(window_t*, uint32_t*, int), void (*kbd_cb)(window_t*, char), void (*click_cb)(window_t*, int, int)) {
    if (num_windows >= MAX_WINDOWS) return 0;
    window_t *win = &windows[num_windows++];
    win->id = num_windows; win->x = x; win->y = y; win->w = w; win->h = h;
    for (int i=0; i<63 && title[i]; i++) win->title[i] = title[i]; win->title[63] = 0;
    win->is_visible = 0; win->is_focused = 0;
    win->draw_cb = draw_cb; win->kbd_cb = kbd_cb; win->click_cb = click_cb;
    win->text_len = 0; win->text_buf[0] = 0;
    if (!win_head) win_head = win_tail = win;
    else { win_tail->next = win; win_tail = win; }
    return win;
}
static void draw_window_frame(window_t *win) {
    if (!win->is_visible) return;
    
    // Draw modern macOS-like window frame
    // Shadows (simple)
    draw_rounded_rect_alpha(win->x - 5, win->y - 5, win->w + 10, win->h + 10, 8, 0x000000, 100);
    
    // Window Body
    draw_rounded_rect_alpha(win->x, win->y, win->w, win->h, 8, 0x111625, theme_alpha);
    draw_border(win->x, win->y, win->w, win->h, win->is_focused ? 0x334455 : 0x223344);
    
    // Titlebar
    draw_rounded_rect_alpha(win->x, win->y, win->w, 28, 8, win->is_focused ? 0x181F2F : 0x111625, 255);
    // Draw straight bottom corners for titlebar to seamlessly connect to body
    draw_rect_alpha(win->x, win->y + 20, win->w, 8, win->is_focused ? 0x181F2F : 0x111625, 255);
    
    // Traffic lights (close, minimize, maximize)
    draw_rounded_rect_alpha(win->x + 10, win->y + 9, 10, 10, 5, 0xFF5F56, 255); // Red
    draw_rounded_rect_alpha(win->x + 25, win->y + 9, 10, 10, 5, 0xFFBD2E, 255); // Yellow
    draw_rounded_rect_alpha(win->x + 40, win->y + 9, 10, 10, 5, 0x27C93F, 255); // Green
    
    // Title
    int title_len = 0; while (win->title[title_len]) title_len++;
    draw_string(win->x + (win->w / 2) - (title_len * 4), win->y + 8, win->title, 0xEEEEEE);
}

// ==== TERMINAL ====
static char term_lines[16][80];
static int term_num_lines = 0;
static void term_print(const char *msg) {
    if (term_num_lines < 16) {
        int i=0; while(msg[i] && i<79) { term_lines[term_num_lines][i] = msg[i]; i++; }
        term_lines[term_num_lines][i] = 0; term_num_lines++;
    } else {
        for(int j=1; j<16; j++) for(int i=0; i<80; i++) term_lines[j-1][i] = term_lines[j][i];
        int i=0; while(msg[i] && i<79) { term_lines[15][i] = msg[i]; i++; }
        term_lines[15][i] = 0;
    }
}
static void terminal_draw(window_t *win, uint32_t *buf, int pitch) {
    draw_window_frame(win);
    int y = win->y + 35;
    for(int i=0; i<term_num_lines; i++) { draw_string(win->x + 10, y, term_lines[i], 0xFFFFFF); y += 15; }
    draw_string(win->x + 10, y, "$ ", 0x00FFFF);
    draw_string(win->x + 26, y, win->text_buf, 0xFFFFFF);
    if (win->is_focused) draw_rect(win->x + 26 + win->text_len * 8, y, 8, 16, 0x00FF00);
}
static void terminal_kbd(window_t *win, char c) {
    if (c == 8 && win->text_len > 0) { win->text_len--; win->text_buf[win->text_len] = 0; mark_window_dirty(win); }
    else if (c >= 32 && c <= 126 && win->text_len < 79) { win->text_buf[win->text_len++] = c; win->text_buf[win->text_len] = 0; mark_window_dirty(win); }
    else if (c == '\n' || c == '\r') {
        if (win->text_len > 0) {
            char p[100]; int k=0;
            p[k++]='>'; p[k++]=' ';
            for(int i=0;i<win->text_len;i++) p[k++]=win->text_buf[i]; p[k]=0;
            term_print(p);

            int pid = tool_exec(win->text_buf);
            if (pid > 0) {
                char msg[64] = "Process started PID: ";
                char pstr[16]; u_itoa(pid, pstr);
                int m=21, pi=0; while(pstr[pi]) msg[m++]=pstr[pi++]; msg[m]=0;
                term_print(msg);
            }
            else term_print("Exec failed");
            win->text_len = 0; win->text_buf[0] = 0;
        }
        mark_window_dirty(win);
    }
}

// ==== FILES ====
static char fm_files[32][64];
static int fm_num_files = -1;
static void fm_refresh(void) {
    char buf[1024]; int64_t ret = sys_dir_list("/", buf, sizeof(buf));
    fm_num_files = 0;
    if (ret <= 0) return;
    if (ret > sizeof(buf)) ret = sizeof(buf);

    int pos = 0;
    while(pos < ret && fm_num_files < 32) {
        if (buf[pos] == 0) { pos++; continue; }
        int i=0;
        while(pos < ret && buf[pos]) {
            if (i < 31) fm_files[fm_num_files][i++] = buf[pos];
            pos++;
        }
        fm_files[fm_num_files][i] = 0;
        fm_num_files++;
        if (pos < ret && buf[pos] == 0) pos++;
    }
}
static void fm_draw(window_t *win, uint32_t *buf, int pitch) {
    draw_window_frame(win);
    if (fm_num_files == -1) fm_refresh();
    
    // Sidebar
    draw_rect_alpha(win->x, win->y + 28, 120, win->h - 28, 0x181F2F, 200);
    draw_string(win->x + 10, win->y + 40, "Home", 0xAAAAAA);
    draw_string(win->x + 10, win->y + 60, "Desktop", 0xAAAAAA);
    draw_string(win->x + 10, win->y + 80, "Downloads", 0xAAAAAA);
    draw_string(win->x + 10, win->y + 100, "Documents", 0xAAAAAA);
    draw_string(win->x + 10, win->y + 120, "Pictures", 0xAAAAAA);
    draw_string(win->x + 10, win->y + 140, "Videos", 0xAAAAAA);
    draw_string(win->x + 10, win->y + 170, "This PC", 0xFFFFFF);
    
    // Main area
    draw_string(win->x + 130, win->y + 40, "Volume: /", 0xFFFFFF);
    draw_rect_alpha(win->x + 130, win->y + 60, win->w - 140, 1, 0x445566, 255);
    
    int cx = win->x + 140, cy = win->y + 80;
    for (int i = 0; i < fm_num_files; i++) {
        draw_rounded_rect_alpha(cx, cy, 40, 40, 5, 0x00AAFF, 255);
        draw_string(cx, cy + 45, fm_files[i], 0xFFFFFF);
        cx += 110;
        if (cx > win->x + win->w - 90) { cx = win->x + 140; cy += 80; }
    }
}

// ==== CODE STUDIO ====
static char code_path[64] = "/KEEP.TXT";
static int code_loaded = 0;
static int code_save_status = 0;
static void codestudio_draw(window_t *win, uint32_t *buf, int pitch) {
    draw_window_frame(win);
    if (!code_loaded) {
        int64_t ret = tool_read_file(code_path, win->text_buf, sizeof(win->text_buf) - 1);
        if (ret < 0) ret = 0;
        if (ret > sizeof(win->text_buf) - 1) ret = sizeof(win->text_buf) - 1;
        win->text_len = ret;
        win->text_buf[win->text_len] = 0; code_loaded = 1;
    }
    draw_rect_alpha(win->x + 1, win->y + 25, 120, win->h - 26, 0x151A25, 255);
    draw_string(win->x + 5, win->y + 35, "EXPLORER", 0xAAAAAA);
    draw_string(win->x + 15, win->y + 55, code_path, 0x00FFFF);
    draw_rect(win->x + 15, win->y + 85, 60, 20, 0x0055AA);
    draw_string(win->x + 25, win->y + 91, "SAVE", 0xFFFFFF);
    if (code_save_status == 1) draw_string(win->x + 85, win->y + 91, "[ Saved  ]", 0x00FF00);
    else if (code_save_status == -1) draw_string(win->x + 85, win->y + 91, "[ Failed ]", 0xFF0000);

    int tx = win->x + 130, ty = win->y + 35;
    for(int i=0; i<win->text_len; i++) {
        char c = win->text_buf[i];
        if (c == '\n') { tx = win->x + 130; ty += 15; }
        else {
            draw_char(tx, ty, c, 0xFFFFFF); tx += 8;
            if (tx > win->x + win->w - 10) { tx = win->x + 130; ty += 15; }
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
    if (mx >= 15 && mx <= 75 && my >= 85 && my <= 105) {
        int64_t ret = tool_write_file(code_path, win->text_buf, win->text_len);
        if (ret < 0) code_save_status = -1;
        else code_save_status = 1;
        mark_window_dirty(win);
    }
}

// ==== SYSMON ====
static struct proc_stat_rec ps_cache[10];
static int ps_cache_count = 0;
static int ps_cache_stale = 1;
static void ps_refresh(void) {
    int64_t bytes = sys_proc_stat(ps_cache, sizeof(ps_cache));
    ps_cache_count = bytes > 0 ? bytes / sizeof(struct proc_stat_rec) : 0;
    ps_cache_stale = 0;
}
static void sysmon_draw(window_t *win, uint32_t *buf, int pitch) {
    draw_window_frame(win);
    if (ps_cache_stale) ps_refresh();
    draw_string(win->x + 10, win->y + 30, "PID   TICKS    NAME", 0x00FFFF);
    int y = win->y + 50;
    for (int i = 0; i < ps_cache_count && i < 10; i++) {
        char pstr[16]; u_itoa(ps_cache[i].pid, pstr);
        char tstr[16]; u_itoa(ps_cache[i].ticks, tstr);
        ps_cache[i].name[23] = 0; // enforce bounds
        draw_string(win->x + 10, y, pstr, 0xFFFFFF);
        draw_string(win->x + 50, y, tstr, 0xFFFFFF);
        draw_string(win->x + 120, y, ps_cache[i].name, 0xFFFFFF);
        y += 15;
    }
}

// ==== CAPABILITY UI ====
static void cap_draw(window_t *win, uint32_t *buf, int pitch) {
    draw_window_frame(win);
    if (ps_cache_stale) ps_refresh();
    draw_string(win->x + 10, win->y + 30, "SUTRA OS SECURITY / CAPABILITIES", 0x00FF00);
    draw_string(win->x + 10, win->y + 50, "PID   NAME       CAPS", 0x00FFFF);
    int y = win->y + 70;
    for (int i = 0; i < ps_cache_count && i < 10; i++) {
        char pstr[16]; u_itoa(ps_cache[i].pid, pstr);
        ps_cache[i].name[23] = 0;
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

// ==== SETTINGS ====
static void settings_draw(window_t *win, uint32_t *buf, int pitch) {
    draw_window_frame(win);
    draw_string(win->x + 10, win->y + 30, "System Settings", 0x00FFFF);
    draw_string(win->x + 10, win->y + 60, "Window Transparency:", 0xFFFFFF);
    draw_rect(win->x + 160, win->y + 55, 60, 20, theme_alpha == 240 ? 0x00AAFF : 0x555555);
    draw_string(win->x + 175, win->y + 60, "ON", 0xFFFFFF);
    draw_rect(win->x + 230, win->y + 55, 60, 20, theme_alpha == 255 ? 0x00AAFF : 0x555555);
    draw_string(win->x + 240, win->y + 60, "OFF", 0xFFFFFF);
}
static void settings_click(window_t *win, int mx, int my) {
    if (my >= 55 && my <= 75) {
        if (mx >= 160 && mx <= 220) { theme_alpha = 240; mark_all_dirty(); }
        else if (mx >= 230 && mx <= 290) { theme_alpha = 255; mark_all_dirty(); }
    }
}

// ==== SUTRA AI ====
static char ai_lines[20][80];
static int ai_num_lines = 0;
static void ai_print(const char *msg) {
    if (ai_num_lines < 20) {
        int i=0; while(msg[i] && i<79) { ai_lines[ai_num_lines][i] = msg[i]; i++; }
        ai_lines[ai_num_lines][i] = 0; ai_num_lines++;
    } else {
        for(int j=1; j<20; j++) for(int i=0; i<80; i++) ai_lines[j-1][i] = ai_lines[j][i];
        int i=0; while(msg[i] && i<79) { ai_lines[19][i] = msg[i]; i++; }
        ai_lines[19][i] = 0;
    }
}
static void ai_draw(window_t *win, uint32_t *buf, int pitch) {
    draw_window_frame(win);
    int y = win->y + 35;
    for(int i=0; i<ai_num_lines; i++) { 
        uint32_t color = (ai_lines[i][0] == '>') ? 0xFFFFFF : 0xFF00FF;
        draw_string(win->x + 10, y, ai_lines[i], color); 
        y += 15; 
    }
    draw_string(win->x + 10, y, "> ", 0x00FFFF);
    draw_string(win->x + 26, y, win->text_buf, 0xFFFFFF);
    if (win->is_focused) draw_rect(win->x + 26 + win->text_len * 8, y, 8, 16, 0x00FFCC);
}
static int str_contains(const char *str, const char *sub) {
    int i = 0, j = 0;
    while (str[i]) {
        j = 0;
        while (str[i + j] && sub[j] && (str[i + j] == sub[j] - 32 || str[i + j] == sub[j] + 32)) j++;
        if (!sub[j]) return 1;
        i++;
    }
    return 0;
}
static void ai_kbd(window_t *win, char c) {
    if (c == 8 && win->text_len > 0) { win->text_len--; win->text_buf[win->text_len] = 0; mark_window_dirty(win); }
    else if (c >= 32 && c <= 126 && win->text_len < 79) { win->text_buf[win->text_len++] = c; win->text_buf[win->text_len] = 0; mark_window_dirty(win); }
    else if (c == '\n' || c == '\r') {
        if (win->text_len > 0) {
            char p[100]; int k=0;
            p[k++]='>'; p[k++]=' ';
            for(int i=0;i<win->text_len;i++) p[k++]=win->text_buf[i]; p[k]=0;
            ai_print(p);
            char *input = win->text_buf;
            if (str_contains(input, "hello") || str_contains(input, "hi")) {
                ai_print("SUTRA AI: Hello user. I am online.");
            } else if (str_contains(input, "who")) {
                ai_print("SUTRA AI: I am SUTRA AI, running natively on bare metal x86_64.");
            } else if (str_contains(input, "status")) {
                ai_print("SUTRA AI: Kernel stable. Interrupts unmasked. UI fluid.");
            } else if (str_contains(input, "hack")) {
                ai_print("SUTRA AI: Bypassing mainframe... Access granted.");
            } else {
                ai_print("SUTRA AI: Input received. Phase 9 full inference pending.");
            }
            win->text_len = 0; win->text_buf[0] = 0;
        }
        mark_window_dirty(win);
    }
}

static void draw_shell(void) {
    draw_rect(0, 0, SCREEN_W, SCREEN_H, 0x050510);
    
    draw_rect(0, 0, SCREEN_W, 28, 0x000000);
    draw_border(0, 28, SCREEN_W, 1, 0x00FFCC);
    draw_string(20, 8, "S U T R A   O S", 0x00FFCC);
    draw_string(SCREEN_W / 2 - 80, 8, "< Think . Build . Execute >", 0xFF00FF);
    
    char ticks[16]; u_itoa(ui_events, ticks);
    draw_string(SCREEN_W - 180, 8, "UI EVENTS:", 0xAAAAAA); draw_string(SCREEN_W - 90, 8, ticks, 0x00FFCC);

    int dock_x = SCREEN_W > 430 ? (SCREEN_W - 430) / 2 : 0;
    int dock_y = SCREEN_H - 55;
    draw_rect(dock_x, dock_y, 430, 50, 0x0A001A);
    draw_border(dock_x, dock_y, 430, 50, 0x00FFCC);
    draw_border(dock_x - 1, dock_y - 1, 432, 52, 0xFF00FF);

    int spacing = 60;
    draw_rect(dock_x + 10, dock_y + 10, 30, 30, 0x334455); draw_string(dock_x + 10, dock_y - 12, "SYS", 0x00FFCC);
    draw_rect(dock_x + 10 + spacing, dock_y + 10, 30, 30, 0x0055AA); draw_string(dock_x + 5 + spacing, dock_y - 12, "CODE", 0x00FFCC);
    draw_rect(dock_x + 10 + spacing*2, dock_y + 10, 30, 30, 0x00AA55); draw_string(dock_x + 5 + spacing*2, dock_y - 12, "TERM", 0x00FFCC);
    draw_rect(dock_x + 10 + spacing*3, dock_y + 10, 30, 30, 0x664422); draw_string(dock_x + 5 + spacing*3, dock_y - 12, "FILE", 0x00FFCC);
    draw_rect(dock_x + 10 + spacing*4, dock_y + 10, 30, 30, 0xAA2222); draw_string(dock_x + 5 + spacing*4, dock_y - 12, "SET", 0x00FFCC);
    draw_rect(dock_x + 10 + spacing*5, dock_y + 10, 30, 30, 0x446666); draw_string(dock_x + 5 + spacing*5, dock_y - 12, "CAP", 0x00FFCC);
    draw_rect(dock_x + 10 + spacing*6, dock_y + 10, 30, 30, 0x992299); draw_string(dock_x + 5 + spacing*6, dock_y - 12, "AI", 0x00FFCC);
}

static void draw_cursor(int x, int y) {
    for (int cy = 0; cy < 10; cy++) {
        for (int cx = 0; cx < 10; cx++) {
            int px = x + cx, py = y + cy;
            if (px >= 0 && px < fb_info.width && py >= 0 && py < fb_info.height) {
                if (cx == 0 || cy == 0 || cx == cy) fb_back[py * fb_info.width + px] = 0xFFFFFF;
                else if (cx < cy) fb_back[py * fb_info.width + px] = 0x000000;
            }
        }
    }
}

// ==== BOOT SCREEN ====
static void draw_boot_screen(int progress) {
    draw_rect(0, 0, fb_info.width, fb_info.height, 0x000000);
    draw_string(640 - 40, 300, "SUTRA OS", 0x00FFFF);
    draw_string(640 - 90, 330, "THINK . BUILD . EXECUTE", 0xFFFFFF);
    draw_border(540, 400, 200, 20, 0x334455);
    draw_rect(542, 402, (196 * progress) / 100, 16, 0x00FFFF);
    uint32_t *d = fb_front; uint32_t *s = fb_back;
    for (uint32_t y = 0; y < fb_info.height; y++) {
        for (uint32_t x = 0; x < fb_info.width; x++) {
            d[y * (fb_info.pitch / 4) + x] = s[y * fb_info.width + x];
        }
    }
}

// ==== MAIN ====
void _start(void) {
    if (sys_get_fb_info(&fb_info) != 0) sys_exit(1);
    if (fb_info.width < 800 || fb_info.height < 600 || fb_info.bpp != 32) sys_exit(3);
    
    if (fb_info.width > MAX_FB_WIDTH) fb_info.width = MAX_FB_WIDTH;
    if (fb_info.height > MAX_FB_HEIGHT) fb_info.height = MAX_FB_HEIGHT;
    uint64_t map = sys_mmap_fb();
    if (map == 0 || map == (uint64_t)-1) sys_exit(2);
    fb_front = (uint32_t *)map;
    clip_w = fb_info.width;
    clip_h = fb_info.height;
    dirty_x1 = fb_info.width;
    dirty_y1 = fb_info.height;

    set_clip(0, 0, fb_info.width, fb_info.height);
    for (int p = 0; p <= 100; p += 20) {
        draw_boot_screen(p);
        for(volatile int j = 0; j < 5000000; j++); // Boot delay
    }

    window_t *w_sys  = create_window(50, 50, 300, 300, "System Monitor", sysmon_draw, 0, 0);
    window_t *w_term = create_window(100, 100, 400, 300, "Terminal", terminal_draw, terminal_kbd, 0);
    window_t *w_fm   = create_window(150, 250, 350, 300, "Files", fm_draw, 0, 0);
    window_t *w_code = create_window(300, 150, 500, 400, "Code Studio", codestudio_draw, codestudio_kbd, codestudio_click);
    window_t *w_set  = create_window(500, 200, 350, 200, "Settings", settings_draw, 0, settings_click);
    window_t *w_cap  = create_window(600, 250, 450, 300, "Capabilities", cap_draw, 0, 0);
    window_t *w_ai   = create_window(700, 100, 350, 400, "SUTRA AI", ai_draw, ai_kbd, 0);

    w_term->is_visible = 1; w_fm->is_visible = 1; term_print("SUTRA OS Desktop initialized.");

    int64_t _r; __asm__ volatile("int $0x80" : "=a"(_r) : "a"(1), "D"(1), "S"("INIT DONE\n"), "d"(10));

    mark_all_dirty();

    while (1) {
        if (dirty_x1 < dirty_x2 && dirty_y1 < dirty_y2) {
            set_clip(dirty_x1, dirty_y1, dirty_x2 - dirty_x1, dirty_y2 - dirty_y1);
            draw_shell();
            window_t *curr = win_head;
            while (curr) {
                if (curr->is_visible) {
                    // Intersect window bounds (+ shadow) with dirty region for per-window clipping
                    int wx1 = curr->x, wy1 = curr->y;
                    int wx2 = curr->x + curr->w + 10, wy2 = curr->y + curr->h + 10;
                    int ix1 = dirty_x1 > wx1 ? dirty_x1 : wx1;
                    int iy1 = dirty_y1 > wy1 ? dirty_y1 : wy1;
                    int ix2 = dirty_x2 < wx2 ? dirty_x2 : wx2;
                    int iy2 = dirty_y2 < wy2 ? dirty_y2 : wy2;
                    if (ix1 < ix2 && iy1 < iy2) {
                        set_clip(ix1, iy1, ix2 - ix1, iy2 - iy1);
                        curr->draw_cb(curr, fb_back, fb_info.width);
                    }
                }
                curr = curr->next;
            }
            set_clip(dirty_x1, dirty_y1, dirty_x2 - dirty_x1, dirty_y2 - dirty_y1);
            draw_cursor(cursor_x, cursor_y);

            uint32_t *d = fb_front; uint32_t *s = fb_back;
            uint64_t copied = 0;
            for (int y = dirty_y1; y < dirty_y2; y++) {
                for (int x = dirty_x1; x < dirty_x2; x++) {
                    d[y * (fb_info.pitch / 4) + x] = s[y * fb_info.width + x];
                    copied++;
                }
            }
            stat_dirty_pixels += copied;
            if (copied >= fb_info.width * fb_info.height) stat_full_redraws++;

            dirty_x1 = 1280; dirty_y1 = 720; dirty_x2 = 0; dirty_y2 = 0;
            old_cursor_x = cursor_x; old_cursor_y = cursor_y;
        }

        struct gui_event ev;
        if (sys_read_event(&ev) == 1) {
            stat_events++;
            ui_events++;
            if (ev.type == 1) {
                uint32_t flags = ev.data1;
                int dx = (int8_t)ev.data2;
                int dy = (int8_t)ev.data3;
                int nx = cursor_x + dx;
                int ny = cursor_y - dy;
                if (nx < 0) nx = 0;
                if (nx >= fb_info.width) nx = fb_info.width - 1;
                if (ny < 0) ny = 0;
                if (ny >= fb_info.height) ny = fb_info.height - 1;

                if (nx != old_cursor_x || ny != old_cursor_y) {
                    mark_dirty(old_cursor_x, old_cursor_y, 10, 10);
                    mark_dirty(nx, ny, 10, 10);
                }
                cursor_x = nx;
                cursor_y = ny;

                if (drag_win) {
                    mark_window_dirty(drag_win);
                    int nx = cursor_x - drag_off_x;
                    int ny = cursor_y - drag_off_y;
                    if (nx < -drag_win->w + 40) nx = -drag_win->w + 40;
                    if (nx > 1240) nx = 1240;
                    if (ny < 30) ny = 30;
                    if (ny > 690) ny = 690;
                    drag_win->x = nx;
                    drag_win->y = ny;
                    mark_window_dirty(drag_win);
                }

                int left_down = flags & 1;
                if (left_down && !cursor_down) {
                    cursor_down = 1;
                    // Dock (taskbar) has highest z-order — check before windows
                    int dock_hit = 0;
                    if (cursor_y >= 670 && cursor_y <= 710) {
                        if (cursor_x >= 410 && cursor_x <= 440) { w_sys->is_visible = 1; bring_to_front(w_sys); w_sys->is_focused = 1; dock_hit = 1; }
                        else if (cursor_x >= 470 && cursor_x <= 500) { w_code->is_visible = 1; bring_to_front(w_code); w_code->is_focused = 1; dock_hit = 1; }
                        else if (cursor_x >= 530 && cursor_x <= 560) { w_term->is_visible = 1; bring_to_front(w_term); w_term->is_focused = 1; dock_hit = 1; }
                        else if (cursor_x >= 590 && cursor_x <= 620) { w_fm->is_visible = 1; bring_to_front(w_fm); w_fm->is_focused = 1; dock_hit = 1; }
                        else if (cursor_x >= 650 && cursor_x <= 680) { w_set->is_visible = 1; bring_to_front(w_set); w_set->is_focused = 1; dock_hit = 1; }
                        else if (cursor_x >= 710 && cursor_x <= 740) { w_cap->is_visible = 1; bring_to_front(w_cap); w_cap->is_focused = 1; dock_hit = 1; }
                        else if (cursor_x >= 770 && cursor_x <= 800) { w_ai->is_visible = 1; bring_to_front(w_ai); w_ai->is_focused = 1; dock_hit = 1; }
                    }
                    if (!dock_hit) {
                        window_t *hit = 0; window_t *curr = win_head;
                        while (curr) {
                            if (curr->is_focused) { curr->is_focused = 0; mark_window_dirty(curr); }
                            if (curr->is_visible && cursor_x >= curr->x && cursor_x < curr->x + curr->w && cursor_y >= curr->y && cursor_y < curr->y + curr->h) hit = curr;
                            curr = curr->next;
                        }
                        if (hit) {
                            hit->is_focused = 1; bring_to_front(hit);
                            
                            if (cursor_x >= hit->x + 10 && cursor_x <= hit->x + 20 && cursor_y >= hit->y + 9 && cursor_y <= hit->y + 19) {
                                // Close button
                                hit->is_focused = 0; hit->is_visible = 0; mark_window_dirty(hit);
                            }
                            else if (cursor_y < hit->y + 28) { drag_win = hit; drag_off_x = cursor_x - hit->x; drag_off_y = cursor_y - hit->y; }
                            else if (hit->click_cb) hit->click_cb(hit, cursor_x - hit->x, cursor_y - hit->y);
                        }
                    }
                } else if (!left_down && cursor_down) { cursor_down = 0; drag_win = 0; }

                if (ui_events % 50 == 0) {
                    ps_cache_stale = 1;
                    if (w_sys->is_visible) mark_window_dirty(w_sys);
                    if (w_cap->is_visible) mark_window_dirty(w_cap);
                    if (w_fm->is_visible) { fm_num_files = -1; mark_window_dirty(w_fm); }
                }
            } else if (ev.type == 2) {
                char c = (char)ev.data2;
                if (c) {
                    if (win_tail && win_tail->is_visible && win_tail->is_focused && win_tail->kbd_cb) win_tail->kbd_cb(win_tail, c);
                }
            }
        } else {
            stat_yields++;
            sys_yield();
        }
    }
}