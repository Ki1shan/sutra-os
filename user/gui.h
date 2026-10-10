#pragma once
#include <stdint.h>

/* Userspace syscall numbers — MUST match the kernel dispatcher
 * (kernel/arch/x86_64/cpu/syscall.c) and kernel/arch/x86_64/cpu/syscall.h.
 * Previously SYS_EXIT/SYS_YIELD here were 0/3, which aliased the kernel's
 * default(-ENOSYS)/SYS_WAIT — so sys_exit() never exited and sys_yield()
 * actually invoked wait with garbage args. Corrected to the real ABI. */
#define SYS_WRITE       1
#define SYS_MMAP_FB     4
#define SYS_GET_FB_INFO 5
#define SYS_READ_EVENT  6
#define SYS_YIELD       16
#define SYS_HOST_CURSOR 51
#define SYS_DISPLAY_POLL 52
#define SYS_EXIT        60

struct fb_info {
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t bpp;
};

struct gui_event {
    uint32_t type;
    uint32_t data1;
    uint32_t data2;
    uint32_t data3;
};

static inline void sys_exit(int status) {
    asm volatile("int $0x80" : : "a"(SYS_EXIT), "D"(status));
}

static inline void sys_yield(void) {
    asm volatile("int $0x80" : : "a"(SYS_YIELD));
}

static inline uint64_t sys_mmap_fb(void) {
    uint64_t ret;
    asm volatile("int $0x80" : "=a"(ret) : "a"(SYS_MMAP_FB));
    return ret;
}

static inline int sys_get_fb_info(struct fb_info *info) {
    uint64_t ret;
    asm volatile("int $0x80" : "=a"(ret) : "a"(SYS_GET_FB_INFO), "D"(info) : "memory");
    return ret;
}

static inline int sys_read_event(struct gui_event *ev) {
    uint64_t ret;
    asm volatile("int $0x80" : "=a"(ret) : "a"(SYS_READ_EVENT), "D"(ev) : "memory");
    return ret;
}

/* 1 if the host composites the hardware cursor (suppress our software one). */
static inline int sys_host_cursor(void) {
    uint64_t ret;
    asm volatile("int $0x80" : "=a"(ret) : "a"(SYS_HOST_CURSOR) : "memory");
    return (int)ret;
}

/* Poll host-controlled display geometry. Returns 1 after a resize, 0 when
 * unchanged/unavailable, or a negative kernel error. */
static inline int sys_display_poll(void) {
    int64_t ret;
    asm volatile("int $0x80" : "=a"(ret) : "a"(SYS_DISPLAY_POLL) : "memory");
    return (int)ret;
}
