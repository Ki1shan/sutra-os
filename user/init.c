#include "gui.h"
#include "font_data.h"

#define MAX_WINDOWS 16

typedef struct window {
    int id;
    int x, y, w, h;
    char title[64];
    int is_visible;
    int is_focused;
    void (*draw_cb)(struct window *win, uint32_t *buf, int pitch);
    struct window *next;
} window_t;

extern const uint8_t _binary_bg_wallpaper_bgra_start[];

static struct fb_info fb_info;
static uint32_t *fb_front;
static uint32_t fb_back[1280 * 720];

window_t windows[MAX_WINDOWS];
int num_windows = 0;
window_t *win_head = 0;
window_t *win_tail = 0;

static uint32_t cursor_x = 640;
static uint32_t cursor_y = 360;
static int cursor_down = 0;
static window_t *drag_win = 0;
static int drag_off_x = 0;
static int drag_off_y = 0;

// ================= GRAPHICS PRIMITIVES =================

static void draw_rect(int dx, int dy, int w, int h, uint32_t color) {
    for (int y = 0; y < h; y++) {
        if (dy + y < 0 || dy + y >= 720) continue;
        for (int x = 0; x < w; x++) {
            if (dx + x < 0 || dx + x >= 1280) continue;
            fb_back[(dy + y) * 1280 + (dx + x)] = color;
        }
    }
}

static void draw_rect_alpha(int dx, int dy, int w, int h, uint32_t color, uint8_t a) {
    if (a == 255) { draw_rect(dx, dy, w, h, color); return; }
    if (a == 0) return;
    
    uint8_t r = (color >> 16) & 0xFF;
    uint8_t g = (color >> 8) & 0xFF;
    uint8_t b = color & 0xFF;
    
    for (int y = 0; y < h; y++) {
        if (dy + y < 0 || dy + y >= 720) continue;
        for (int x = 0; x < w; x++) {
            if (dx + x < 0 || dx + x >= 1280) continue;
            
            uint32_t bg = fb_back[(dy + y) * 1280 + (dx + x)];
            uint8_t bg_b = bg & 0xFF;
            uint8_t bg_g = (bg >> 8) & 0xFF;
            uint8_t bg_r = (bg >> 16) & 0xFF;
            
            uint8_t out_r = (r * a + bg_r * (255 - a)) / 255;
            uint8_t out_g = (g * a + bg_g * (255 - a)) / 255;
            uint8_t out_b = (b * a + bg_b * (255 - a)) / 255;
            
            fb_back[(dy + y) * 1280 + (dx + x)] = (out_r << 16) | (out_g << 8) | out_b;
        }
    }
}

static void draw_char(int dx, int dy, char c, uint32_t color) {
    if (c < 32 || c > 126) return;
    const uint8_t *glyph = font_bitmap[(int)c];
    for (int y = 0; y < 16; y++) {
        if (dy + y < 0 || dy + y >= 720) continue;
        for (int x = 0; x < 8; x++) {
            if (dx + x < 0 || dx + x >= 1280) continue;
            if (glyph[y] & (1 << (7 - x))) {
                fb_back[(dy + y) * 1280 + (dx + x)] = color;
            }
        }
    }
}

static void draw_string(int dx, int dy, const char *str, uint32_t color) {
    while (*str) {
        draw_char(dx, dy, *str++, color);
        dx += 8;
    }
}

static void draw_bitmap(int dx, int dy, int w, int h, const uint8_t *src) {
    for (int y = 0; y < h; y++) {
        if (dy + y < 0 || dy + y >= 720) continue;
        for (int x = 0; x < w; x++) {
            if (dx + x < 0 || dx + x >= 1280) continue;
            
            int s_idx = (y * w + x) * 4;
            uint8_t b = src[s_idx];
            uint8_t g = src[s_idx+1];
            uint8_t r = src[s_idx+2];
            uint8_t a = src[s_idx+3];
            
            if (a == 0) continue;
            
            if (a == 255) {
                fb_back[(dy + y) * 1280 + (dx + x)] = (r << 16) | (g << 8) | b;
            } else {
                uint32_t bg = fb_back[(dy + y) * 1280 + (dx + x)];
                uint8_t bg_b = bg & 0xFF;
                uint8_t bg_g = (bg >> 8) & 0xFF;
                uint8_t bg_r = (bg >> 16) & 0xFF;
                
                uint8_t out_r = (r * a + bg_r * (255 - a)) / 255;
                uint8_t out_g = (g * a + bg_g * (255 - a)) / 255;
                uint8_t out_b = (b * a + bg_b * (255 - a)) / 255;
                fb_back[(dy + y) * 1280 + (dx + x)] = (out_r << 16) | (out_g << 8) | out_b;
            }
        }
    }
}

static void draw_border(int dx, int dy, int w, int h, uint32_t color) {
    draw_rect(dx, dy, w, 1, color);
    draw_rect(dx, dy+h-1, w, 1, color);
    draw_rect(dx, dy, 1, h, color);
    draw_rect(dx+w-1, dy, 1, h, color);
}

// ================= WINDOW MANAGER =================

static void bring_to_front(window_t *win) {
    if (win == win_tail) return;
    
    if (win_head == win) {
        win_head = win->next;
    } else {
        window_t *curr = win_head;
        while (curr && curr->next != win) {
            curr = curr->next;
        }
        if (curr) curr->next = win->next;
    }
    
    if (win_tail) win_tail->next = win;
    win->next = 0;
    win_tail = win;
}

window_t *create_window(int x, int y, int w, int h, const char *title, void (*draw_cb)(window_t*, uint32_t*, int)) {
    if (num_windows >= MAX_WINDOWS) return 0;
    window_t *win = &windows[num_windows++];
    win->id = num_windows;
    win->x = x;
    win->y = y;
    win->w = w;
    win->h = h;
    for (int i=0; i<63 && title[i]; i++) win->title[i] = title[i];
    win->title[63] = 0;
    win->is_visible = 0;
    win->is_focused = 0;
    win->draw_cb = draw_cb;
    
    if (!win_head) {
        win_head = win_tail = win;
    } else {
        win_tail->next = win;
        win_tail = win;
    }
    return win;
}

static void draw_window_frame(window_t *win) {
    // Drop shadow
    draw_rect_alpha(win->x + 5, win->y + 5, win->w, win->h, 0x000000, 100);
    
    // Main window background (dark glass)
    draw_rect_alpha(win->x, win->y, win->w, win->h, 0x0A0F1A, 240);
    
    // Border
    draw_border(win->x, win->y, win->w, win->h, win->is_focused ? 0x00A0FF : 0x334455);
    
    // Title bar
    draw_rect_alpha(win->x + 1, win->y + 1, win->w - 2, 24, 0x1A253A, 255);
    draw_string(win->x + 10, win->y + 5, win->title, 0xFFFFFF);
    
    // Close button
    draw_rect(win->x + win->w - 24, win->y + 4, 16, 16, 0xCC3333);
    draw_string(win->x + win->w - 20, win->y + 4, "X", 0xFFFFFF);
}

// ================= APP CALLBACKS =================

static void terminal_draw(window_t *win, uint32_t *buf, int pitch) {
    draw_window_frame(win);
    draw_string(win->x + 10, win->y + 35, "sutra@sutra-os:~", 0x00FF00);
    draw_string(win->x + 10, win->y + 55, "$ SUTRA OS", 0x00FFFF);
    draw_string(win->x + 10, win->y + 75, "$ Version: 1.0-dev", 0xFFFFFF);
    draw_string(win->x + 10, win->y + 95, "$ Kernel: Sutra Kernel", 0xFFFFFF);
    draw_string(win->x + 10, win->y + 115, "$ AI: Native", 0x00FF00);
    draw_string(win->x + 10, win->y + 145, "$ Ready to build something amazing?", 0x00FFFF);
    draw_string(win->x + 10, win->y + 165, "sutra@sutra-os:~$ _", 0x00FF00);
}

static void codestudio_draw(window_t *win, uint32_t *buf, int pitch) {
    draw_window_frame(win);
    // Sidebar
    draw_rect_alpha(win->x + 1, win->y + 25, 120, win->h - 26, 0x151A25, 255);
    draw_string(win->x + 5, win->y + 30, "EXPLORER", 0xAAAAAA);
    draw_string(win->x + 10, win->y + 50, "> src", 0xFFFFFF);
    draw_string(win->x + 20, win->y + 70, "main.py", 0x00FFFF);
    draw_string(win->x + 20, win->y + 90, "utils.py", 0xFFFFFF);
    
    // Editor
    draw_string(win->x + 130, win->y + 30, "def main():", 0xFF5555);
    draw_string(win->x + 140, win->y + 50, "print('Hello Sutra!')", 0x55FF55);
    draw_string(win->x + 130, win->y + 90, "if __name__ == '__main__':", 0xFF5555);
    draw_string(win->x + 140, win->y + 110, "main()", 0xFFFFFF);
    
    // AI Panel
    draw_rect_alpha(win->x + win->w - 150, win->y + 25, 149, win->h - 26, 0x1A2030, 255);
    draw_string(win->x + win->w - 140, win->y + 30, "Sutra AI", 0x00FFFF);
    draw_string(win->x + win->w - 140, win->y + 50, "- Add error handling", 0xAAAAAA);
    draw_string(win->x + win->w - 140, win->y + 70, "- Write tests", 0xAAAAAA);
    draw_rect_alpha(win->x + win->w - 140, win->y + 150, 120, 30, 0x0055AA, 255);
    draw_string(win->x + win->w - 130, win->y + 157, "Apply Suggestion", 0xFFFFFF);
}

static void fm_draw(window_t *win, uint32_t *buf, int pitch) {
    draw_window_frame(win);
    draw_string(win->x + 10, win->y + 40, "Home / Documents", 0xFFFFFF);
    draw_rect_alpha(win->x + 10, win->y + 60, win->w - 20, 1, 0x445566, 255);
    
    draw_rect(win->x + 20, win->y + 80, 40, 40, 0x00AAFF); // Folder icon mock
    draw_string(win->x + 20, win->y + 125, "Projects", 0xFFFFFF);
    
    draw_rect(win->x + 90, win->y + 80, 40, 40, 0x00AAFF);
    draw_string(win->x + 90, win->y + 125, "Downloads", 0xFFFFFF);
    
    draw_rect(win->x + 160, win->y + 80, 40, 40, 0x888888); // File icon mock
    draw_string(win->x + 160, win->y + 125, "notes.txt", 0xFFFFFF);
}

// ================= SHELL UI =================

static void draw_shell(void) {
    // Wallpaper
    draw_bitmap(0, 0, 1280, 720, _binary_bg_wallpaper_bgra_start);
    
    // Top Bar
    draw_rect_alpha(0, 0, 1280, 40, 0x050A15, 230);
    draw_string(20, 12, "SUTRA OS", 0x00FFFF);
    draw_string(110, 12, "AI   Files   System", 0xFFFFFF);
    draw_rect_alpha(450, 5, 300, 30, 0x1A253A, 255);
    draw_string(460, 12, "Search anything...       Ctrl K", 0x888888);
    draw_string(1100, 12, "Mon 26 May 18:24", 0xFFFFFF);
    
    // Left Dock (Launcher)
    draw_rect_alpha(10, 50, 80, 300, 0x050A15, 230);
    draw_rect_alpha(15, 60, 70, 40, 0x1A253A, 255);
    draw_string(25, 72, "Files", 0xFFFFFF);
    draw_rect_alpha(15, 110, 70, 40, 0x1A253A, 255);
    draw_string(25, 122, "Term", 0xFFFFFF);
    draw_rect_alpha(15, 160, 70, 40, 0x1A253A, 255);
    draw_string(25, 172, "Code", 0xFFFFFF);
    draw_rect_alpha(15, 210, 70, 40, 0x1A253A, 255);
    draw_string(25, 222, "Set", 0xFFFFFF);
    
    // Bottom Dock
    draw_rect_alpha(440, 660, 400, 50, 0x050A15, 230);
    draw_rect(450, 665, 40, 40, 0xFF5555); // Mock Chrome
    draw_rect(500, 665, 40, 40, 0x0055FF); // Mock Code
    draw_rect(550, 665, 40, 40, 0x000000); // Mock Term
    draw_rect(600, 665, 40, 40, 0x00AAFF); // Mock Sutra AI
    draw_rect(650, 665, 40, 40, 0xFF8800); // Mock FF
    draw_rect(700, 665, 40, 40, 0x00FF00); // Mock Files
    
    // Right System Overview
    draw_rect_alpha(980, 50, 280, 300, 0x050A15, 230);
    draw_string(1000, 60, "SUTRA OS", 0x00FFFF);
    draw_string(1000, 80, "A Complete, Production-grade", 0xAAAAAA);
    draw_string(1000, 95, "Developer Operating System", 0xAAAAAA);
    
    draw_string(1000, 130, "> Stable kernel & driver support", 0x55FF55);
    draw_string(1000, 150, "> Modern desktop env", 0x55FF55);
    draw_string(1000, 170, "> AI-native interface", 0x55FF55);
    
    draw_rect_alpha(990, 220, 260, 70, 0x1A253A, 255);
    draw_string(1000, 230, "System Overview", 0xFFFFFF);
    draw_string(1000, 255, "CPU      RAM       Disk", 0xAAAAAA);
    draw_string(1000, 275, "23%      6.4GB     120GB", 0xFFFFFF);
}

// ================= MAIN LOOP =================

static void draw_cursor(void) {
    for (int y = 0; y < 10; y++) {
        for (int x = 0; x < 10; x++) {
            if (cursor_x + x < 1280 && cursor_y + y < 720) {
                if (x == 0 || y == 0 || x == y) {
                    fb_back[(cursor_y + y) * 1280 + (cursor_x + x)] = 0xFFFFFF; // White
                } else if (x < y) {
                    fb_back[(cursor_y + y) * 1280 + (cursor_x + x)] = 0x000000; // Black
                }
            }
        }
    }
}

static void render_all(void) {
    draw_shell();
    
    window_t *curr = win_head;
    while (curr) {
        if (curr->is_visible) curr->draw_cb(curr, fb_back, 1280);
        curr = curr->next;
    }
    
    draw_cursor();
    
    uint32_t *d = fb_front;
    uint32_t *s = fb_back;
    for (uint32_t i = 0; i < 1280*720; i++) d[i] = s[i];
}

void _start(void) {
    if (sys_get_fb_info(&fb_info) != 0) sys_exit(1);
    uint64_t map = sys_mmap_fb();
    if (map == 0 || map == (uint64_t)-1) sys_exit(2);
    fb_front = (uint32_t *)map;
    
    window_t *w_term = create_window(350, 250, 400, 250, "Terminal", terminal_draw);
    window_t *w_code = create_window(450, 300, 500, 350, "Code Studio (IDE)", codestudio_draw);
    window_t *w_fm   = create_window(200, 150, 350, 250, "File Manager", fm_draw);
    
    w_term->is_visible = 1;
    w_code->is_visible = 1;
    
    int64_t _r; __asm__ volatile("int $0x80" : "=a"(_r) : "a"(1), "D"(1), "S"("INIT DONE\n"), "d"(10));
    while (1) {
        render_all();
        
        struct gui_event ev;
        if (sys_read_event(&ev) == 0) {
            if (ev.type == 1) { // Move
                cursor_x = ev.data1;
                cursor_y = ev.data2;
                if (drag_win) {
                    drag_win->x = cursor_x - drag_off_x;
                    drag_win->y = cursor_y - drag_off_y;
                }
            } else if (ev.type == 2) { // Down
                cursor_down = 1;
                window_t *hit = 0;
                window_t *curr = win_head;
                while (curr) {
                    curr->is_focused = 0; // Unfocus all
                    if (curr->is_visible && cursor_x >= curr->x && cursor_x < curr->x + curr->w &&
                        cursor_y >= curr->y && cursor_y < curr->y + curr->h) {
                        hit = curr;
                    }
                    curr = curr->next;
                }
                
                if (hit) {
                    hit->is_focused = 1;
                    bring_to_front(hit);
                    
                    // Close button check
                    if (cursor_x >= hit->x + hit->w - 24 && cursor_x <= hit->x + hit->w - 8 &&
                        cursor_y >= hit->y + 4 && cursor_y <= hit->y + 20) {
                        hit->is_visible = 0;
                    } else if (cursor_y < hit->y + 24) { // Title bar drag
                        drag_win = hit;
                        drag_off_x = cursor_x - hit->x;
                        drag_off_y = cursor_y - hit->y;
                    }
                } else {
                    // Check Left Dock clicks
                    if (cursor_x >= 15 && cursor_x <= 85) {
                        if (cursor_y >= 60 && cursor_y <= 100) { w_fm->is_visible = 1; bring_to_front(w_fm); w_fm->is_focused = 1; }
                        else if (cursor_y >= 110 && cursor_y <= 150) { w_term->is_visible = 1; bring_to_front(w_term); w_term->is_focused = 1; }
                        else if (cursor_y >= 160 && cursor_y <= 200) { w_code->is_visible = 1; bring_to_front(w_code); w_code->is_focused = 1; }
                    }
                    // Check Bottom Dock clicks
                    if (cursor_y >= 665 && cursor_y <= 705) {
                        if (cursor_x >= 500 && cursor_x <= 540) { w_code->is_visible = 1; bring_to_front(w_code); w_code->is_focused = 1; }
                        else if (cursor_x >= 550 && cursor_x <= 590) { w_term->is_visible = 1; bring_to_front(w_term); w_term->is_focused = 1; }
                        else if (cursor_x >= 700 && cursor_x <= 740) { w_fm->is_visible = 1; bring_to_front(w_fm); w_fm->is_focused = 1; }
                    }
                }
            } else if (ev.type == 3) { // Up
                cursor_down = 0;
                drag_win = 0;
            }
        } else {
            sys_yield();
        }
    }
}
