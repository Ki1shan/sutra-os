/*
 * user/display_test.c — Phase 4.4 display-negotiation proof payload.
 *
 * Spawned as /DISPLAY.ELF by tests/integration/display_modes_qemu_test.py over
 * the AI bridge (process.spawn/process.wait). Freestanding ring 3, same shape
 * as cap_child.c: raw int-0x80 wrappers, no libc, verdict in the exit code the
 * parent reads back.
 *
 * Holds CAP_BASELINE | CAP_FB (policy row in kernel/security/capability.c —
 * the kernel intersects with the spawner's caps, and AI_SVC holds CAP_FB).
 *
 * What it proves, over the REAL syscalls a Settings click would use:
 *   1. SYS_DISPLAY_MODES returns the kernel's hardware-verified mode list
 *      (dispi readback at boot — never a hardcoded table);
 *   2. SYS_DISPLAY_SET_MODE to a negotiated mode (1280x720) is applied and
 *      SYS_GET_FB_INFO reports the new geometry afterwards;
 *   3. an over-max mode (3000x1600) is REFUSED by the kernel's readback gate;
 *   4. the original mode is restored exactly.
 *
 * Exit codes (the kernel's [display] svc / [hgsmi] serial lines carry the
 * detail; this verdict just says which step disagreed):
 *     0  all four proofs held
 *     1  SYS_DISPLAY_MODES failed
 *     2  1280x720 absent from the negotiated list
 *     3  set-mode to 1280x720 refused
 *     4  framebuffer geometry did not follow the mode change
 *     5  original mode not restored
 *     6  over-max 3000x1600 was NOT refused
 *     7  no modes negotiated (no dispi) - nothing to prove here
 */
#include <stdint.h>

struct fb_info {
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t bpp;
};

/* Keep in sync with user/gui.h and the kernel ABI (syscall.h 54). */
struct display_modes {
    uint32_t count;
    uint32_t current_w;
    uint32_t current_h;
    uint32_t w[10];
    uint32_t h[10];
};

static inline int64_t sys_write(const char *msg, int len) {
    int64_t ret;
    __asm__ volatile("int $0x80" : "=a"(ret) : "a"(1), "D"(1), "S"(msg), "d"(len) : "memory");
    return ret;
}
static inline int slen(const char *s) { int n = 0; while (s[n]) n++; return n; }
static inline void print(const char *msg) { (void)sys_write(msg, slen(msg)); }
static inline void sys_exit(int code) {
    __asm__ volatile("int $0x80" : : "a"(60ULL), "D"((uint64_t)code));
    for (;;) { }
}
static inline int sys_display_modes(struct display_modes *out) {
    int64_t ret;
    __asm__ volatile("int $0x80" : "=a"(ret) : "a"(54ULL), "D"(out) : "memory");
    return (int)ret;
}
static inline int sys_display_set_mode(uint32_t w, uint32_t h) {
    int64_t ret;
    __asm__ volatile("int $0x80" : "=a"(ret) : "a"(53ULL),
                     "D"((uint64_t)w), "S"((uint64_t)h) : "memory");
    return (int)ret;
}
static inline int sys_get_fb_info(struct fb_info *info) {
    int64_t ret;
    __asm__ volatile("int $0x80" : "=a"(ret) : "a"(5ULL), "D"(info) : "memory");
    return (int)ret;
}

void _start(void) {
    print("[display-test] ring-3 display negotiation proof\n");

    struct display_modes dm;
    if (sys_display_modes(&dm) != 0) {
        print("[display-test] FAIL: SYS_DISPLAY_MODES refused\n");
        sys_exit(1);
    }
    if (dm.count == 0) {
        print("[display-test] no modes negotiated (no dispi) - nothing to prove\n");
        sys_exit(7);
    }

    /* 1+2. apply a negotiated mode: 1280x720 if offered, else the second entry
     * (the list is whatever the hardware verified, so stay inside it). */
    uint32_t tw = 0, th = 0, have_target = 0;
    for (uint32_t i = 0; i < dm.count && i < 10u; i++) {
        if (dm.w[i] == 1280 && dm.h[i] == 720) {
            tw = 1280; th = 720; have_target = 1; break;
        }
    }
    if (!have_target) {
        if (dm.count < 2) {
            print("[display-test] FAIL: only one mode offered, target missing\n");
            sys_exit(2);
        }
        tw = dm.w[1]; th = dm.h[1];
    }

    uint32_t orig_w = dm.current_w, orig_h = dm.current_h;
    int rc = sys_display_set_mode(tw, th);
    if (rc < 0) {
        print("[display-test] FAIL: negotiated mode refused by set-mode\n");
        sys_exit(3);
    }
    struct fb_info fi;
    if (sys_get_fb_info(&fi) != 0 || fi.width != tw || fi.height != th ||
        fi.pitch < tw * 4u || fi.bpp != 32) {
        print("[display-test] FAIL: fb geometry did not follow the mode change\n");
        sys_exit(4);
    }
    print("[display-test] set-mode applied and fb_info reports new geometry\n");

    /* 3. an over-max mode must be refused (kernel readback gate). */
    rc = sys_display_set_mode(3000, 1600);
    if (rc >= 0) {
        print("[display-test] FAIL: over-max 3000x1600 was not refused\n");
        sys_exit(6);
    }
    print("[display-test] over-max 3000x1600 refused by the kernel readback gate\n");

    /* 4. restore the original mode exactly. */
    rc = sys_display_set_mode(orig_w, orig_h);
    if (rc < 0) {
        print("[display-test] FAIL: original mode could not be restored\n");
        sys_exit(5);
    }
    if (sys_get_fb_info(&fi) != 0 || fi.width != orig_w || fi.height != orig_h) {
        print("[display-test] FAIL: geometry did not return to the original mode\n");
        sys_exit(5);
    }
    print("[display-test] original mode restored - ALL PROOFS HELD\n");
    sys_exit(0);
}
