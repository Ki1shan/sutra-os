#include "sutra.h"

// Syscall wrappers
static inline int64_t sys_obs_poll_syscall(obs_event_t *ev) {
    int64_t ret;
    __asm__ volatile("int $0x80" : "=a"(ret) : "a"(11), "D"(ev) : "memory");
    return ret;
}

static inline int64_t sys_file_open(const char *path, uint32_t flags) {
    int64_t ret;
    __asm__ volatile("int $0x80" : "=a"(ret) : "a"(12), "D"(path), "S"(flags) : "memory");
    return ret;
}

static inline int64_t sys_file_read(int fd, void *buf, uint32_t len) {
    int64_t ret;
    __asm__ volatile("int $0x80" : "=a"(ret) : "a"(13), "D"(fd), "S"(buf), "d"(len) : "memory");
    return ret;
}

static inline int64_t sys_file_write(int fd, const void *buf, uint32_t len) {
    int64_t ret;
    __asm__ volatile("int $0x80" : "=a"(ret) : "a"(14), "D"(fd), "S"(buf), "d"(len) : "memory");
    return ret;
}

static inline int64_t sys_file_close(int fd) {
    int64_t ret;
    __asm__ volatile("int $0x80" : "=a"(ret) : "a"(15), "D"(fd));
    return ret;
}

static inline int64_t sys_spawn(const char *path) {
    int64_t ret;
    __asm__ volatile("int $0x80" : "=a"(ret) : "a"(2), "D"(path) : "memory");
    return ret;
}

// 1. OBSERVATION LAYER
int obs_poll(obs_event_t *ev) {
    return (int)sys_obs_poll_syscall(ev);
}

// 2. SUTRA VISION
static uint32_t *v_fb;
static int v_w, v_h;
static uint32_t v_snap[1280*720];

void vision_init(uint32_t *fb, int w, int h) {
    v_fb = fb;
    v_w = w;
    v_h = h;
}

int vision_detect_changes(vision_rect_t *out_rects, int max_rects) {
    if (max_rects == 0) return 0;
    
    int min_x = v_w, min_y = v_h, max_x = -1, max_y = -1;
    int diff = 0;
    
    for (int y = 0; y < v_h; y++) {
        for (int x = 0; x < v_w; x++) {
            int idx = y * v_w + x;
            if (v_fb[idx] != v_snap[idx]) {
                if (x < min_x) min_x = x;
                if (y < min_y) min_y = y;
                if (x > max_x) max_x = x;
                if (y > max_y) max_y = y;
                diff = 1;
            }
        }
    }
    
    if (diff) {
        out_rects[0].x = min_x;
        out_rects[0].y = min_y;
        out_rects[0].w = max_x - min_x + 1;
        out_rects[0].h = max_y - min_y + 1;
        return 1;
    }
    
    return 0;
}

void vision_snapshot(void) {
    for (int i = 0; i < v_w * v_h; i++) {
        v_snap[i] = v_fb[i];
    }
}

// 3. CONTEXT ENGINE
static sutra_context_t current_ctx;

/* Build recent_activity from REAL event data (no libc, freestanding). These replace
 * the old hardcoded "Started process"/"Screen changed" mock labels: the string now
 * carries the actual pid / actual changed-region geometry the event reported. */
static void ctx_append_str(char *dst, int *pos, int cap, const char *s) {
    while (*s && *pos < cap - 1) dst[(*pos)++] = *s++;
    dst[*pos] = 0;
}

static void ctx_append_uint(char *dst, int *pos, int cap, uint64_t v) {
    char tmp[20];
    int n = 0;
    if (v == 0) tmp[n++] = '0';
    while (v > 0 && n < 20) { tmp[n++] = (char)('0' + (v % 10)); v /= 10; }
    while (n > 0 && *pos < cap - 1) dst[(*pos)++] = tmp[--n];
    dst[*pos] = 0;
}

void ctx_init(void) {
    current_ctx.active_app_pid = -1;
    current_ctx.recent_syscall_count = 0;
    current_ctx.recent_file_opens = 0;
    current_ctx.last_error[0] = 0;
    current_ctx.recent_activity[0] = 0;
}

void ctx_push_observation(const obs_event_t *ev) {
    int cap = (int)sizeof(current_ctx.recent_activity);
    char *s = current_ctx.recent_activity;
    if (ev->type == OBS_EV_SYSCALL) {
        current_ctx.recent_syscall_count++;
    } else if (ev->type == OBS_EV_PROCESS_CREATE) {
        current_ctx.active_app_pid = ev->pid;
        int p = 0; /* real: "proc <pid> started" from the actual event pid, not a canned label */
        ctx_append_str(s, &p, cap, "proc ");
        ctx_append_uint(s, &p, cap, ev->pid);
        ctx_append_str(s, &p, cap, " started");
    } else if (ev->type == OBS_EV_PROCESS_EXIT) {
        if (current_ctx.active_app_pid == (int)ev->pid) {
            current_ctx.active_app_pid = -1;
        }
        int p = 0; /* real: "proc <pid> exited" from the actual event pid */
        ctx_append_str(s, &p, cap, "proc ");
        ctx_append_uint(s, &p, cap, ev->pid);
        ctx_append_str(s, &p, cap, " exited");
    } else if (ev->type == OBS_EV_FILE_OPEN) {
        current_ctx.recent_file_opens++;
    }
}

void ctx_push_vision(const vision_rect_t *rects, int num_rects) {
    if (num_rects > 0) {
        /* real: describe the actual changed-region geometry ("<w>x<h>@<x>,<y>"), not "Screen changed" */
        int cap = (int)sizeof(current_ctx.recent_activity);
        char *s = current_ctx.recent_activity;
        int p = 0;
        ctx_append_str(s, &p, cap, "rect ");
        ctx_append_uint(s, &p, cap, (uint64_t)rects[0].w);
        ctx_append_str(s, &p, cap, "x");
        ctx_append_uint(s, &p, cap, (uint64_t)rects[0].h);
        ctx_append_str(s, &p, cap, "@");
        ctx_append_uint(s, &p, cap, (uint64_t)rects[0].x);
        ctx_append_str(s, &p, cap, ",");
        ctx_append_uint(s, &p, cap, (uint64_t)rects[0].y);
    }
}

void ctx_get_summary(sutra_context_t *out_ctx) {
    *out_ctx = current_ctx;
}

// 4. OS / TOOL LAYER

static inline int64_t sys_wait_syscall(int pid, int *status) {
    int64_t ret;
    __asm__ volatile("int $0x80" : "=a"(ret) : "a"(3), "D"(pid), "S"(status) : "memory");
    return ret;
}

int tool_wait(int pid, int *status) {
    return (int)sys_wait_syscall(pid, status);
}

int tool_exec(const char *path) {
    return (int)sys_spawn(path);
}

int tool_read_file(const char *path, char *buf, uint32_t max_len) {
    int64_t fd = sys_file_open(path, 1); // VFS_O_RDONLY = 1
    if (fd < 0) return -1;
    int64_t bytes = sys_file_read((int)fd, buf, max_len);
    sys_file_close((int)fd);
    return (int)bytes;
}

int tool_write_file(const char *path, const char *buf, uint32_t len) {
    int64_t fd = sys_file_open(path, 4 | 2); // VFS_O_CREAT | VFS_O_WRONLY = 4 | 2
    if (fd < 0) return -1;
    int64_t bytes = sys_file_write((int)fd, buf, len);
    sys_file_close((int)fd);
    return (int)bytes;
}
