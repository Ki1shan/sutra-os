/*
 * user/sutra_observer.c — Phase 6 exit criterion.
 *
 * Proves the SUTRA Observation + Vision + Context stack runs against the REAL
 * framebuffer and REAL kernel events — no fake_fb, no mocked context strings:
 *
 *   1. queries the REAL framebuffer geometry (sys_get_fb_info) and maps it
 *      (sys_mmap_fb) into this process;
 *   2. runs SUTRA Vision on those REAL pixels: snapshot the live screen, draw a
 *      KNOWN rect INTO the real framebuffer, and require vision_detect_changes to
 *      return that exact rect (proves Vision sees real screen memory), then
 *      snapshot again and require a 0-change result (no-change on the real fb);
 *   3. spawns /CHILD.ELF (a real ring-3 process) and drains the REAL observation
 *      ring (sys_obs_poll) into the Context engine, then reaps the child;
 *   4. prints the REAL derived context — counts plus an activity string built from
 *      actual event data (real pid / real rect geometry), not a canned label — and
 *      a single OBSERVE OK / OBSERVE FAIL verdict.
 *
 * The unfakeable proof is that the detected bounding box exactly equals the rect
 * drawn (100,50,40,30) at the REAL framebuffer's real dimensions (1280x720): a
 * 100x100 fake_fb cannot produce this, and the dimensions come from the real
 * get_fb_info. Used as INIT.ELF by tests/integration/v0.8_observe_test.py.
 */
#include "gui.h"    /* struct fb_info, sys_get_fb_info, sys_mmap_fb, sys_exit */
#include "sutra.h"  /* obs_poll, vision_*, ctx_*, tool_exec, tool_wait */

static void print(const char *m) {
    int n = 0; while (m[n]) n++;
    int64_t r; __asm__ volatile("int $0x80" : "=a"(r) : "a"(1), "D"(1), "S"(m), "d"(n) : "memory");
}

static void print_num(int64_t v) {
    if (v < 0) { print("-"); v = -v; }
    char b[21]; int i = 20; b[20] = 0;
    if (v == 0) b[--i] = '0';
    while (v > 0) { b[--i] = (char)('0' + (v % 10)); v /= 10; }
    print(&b[i]);
}

/* Known probe rectangle drawn into the real framebuffer. */
#define RX 100
#define RY 50
#define RW 40
#define RH 30

void _start(void) {
    print("\n[sutra] observer up (real fb + real events)\n");

    /* ---- REAL framebuffer geometry ---- */
    struct fb_info fb;
    if (sys_get_fb_info(&fb) != 0) { print("[sutra] OBSERVE FAIL: no fb info\n"); sys_exit(1); }
    print("[sutra] fb w="); print_num(fb.width);
    print(" h="); print_num(fb.height);
    print(" pitch="); print_num(fb.pitch);
    print(" bpp="); print_num(fb.bpp); print("\n");

    /* Vision indexes as a packed 32bpp buffer (stride_px == width). Guard it honestly
     * rather than emit wrong bounding boxes on a padded / non-32bpp fb.
     * ponytail: packed-32bpp only; a pitch-aware Vision stride is the upgrade path. */
    if (fb.bpp != 32 || fb.width == 0 || fb.pitch != fb.width * 4) {
        print("[sutra] OBSERVE FAIL: fb not packed 32bpp\n"); sys_exit(2);
    }
    if (fb.width < RX + RW || fb.height < RY + RH) {
        print("[sutra] OBSERVE FAIL: fb too small for probe\n"); sys_exit(2);
    }

    uint64_t map = sys_mmap_fb();
    if (map == 0 || map == (uint64_t)-1) { print("[sutra] OBSERVE FAIL: mmap fb\n"); sys_exit(3); }
    uint32_t *fbp = (uint32_t *)map;

    /* ---- REAL Vision: snapshot live screen, draw a known rect, detect it ---- */
    vision_init(fbp, (int)fb.width, (int)fb.height);
    vision_snapshot();                 /* baseline = whatever is really on screen now */

    for (int y = RY; y < RY + RH; y++)
        for (int x = RX; x < RX + RW; x++)
            fbp[y * (int)fb.width + x] = 0x0000FF00;   /* green probe into the REAL fb */

    vision_rect_t r;
    int n = vision_detect_changes(&r, 1);
    print("[sutra] vision n="); print_num(n);
    print(" rect x="); print_num(r.x); print(" y="); print_num(r.y);
    print(" w="); print_num(r.w); print(" h="); print_num(r.h); print("\n");
    int vision_ok = (n == 1 && r.x == RX && r.y == RY && r.w == RW && r.h == RH);

    /* Feed the REAL detected geometry into Context, then show the derived string. */
    ctx_push_vision(&r, n);
    { sutra_context_t c0; ctx_get_summary(&c0);
      print("[sutra] ctx vision activity='"); print(c0.recent_activity); print("'\n"); }

    /* No-change case on the REAL fb: snapshot the now-drawn screen, detect again -> 0. */
    vision_rect_t r2;
    vision_snapshot();
    int n0 = vision_detect_changes(&r2, 1);
    print("[sutra] vision nochange n="); print_num(n0); print("\n");
    int nochange_ok = (n0 == 0);

    /* ---- REAL Observation + Context: spawn a real child, drain the real event ring ---- */
    int cpid = tool_exec("/CHILD.ELF");
    print("[sutra] spawned child pid="); print_num(cpid); print("\n");

    obs_event_t ev;
    int status = -1, reaped = 0;
    for (int i = 0; i < 200000; i++) {
        while (obs_poll(&ev) == 1) ctx_push_observation(&ev);
        if (!reaped && cpid > 0 && tool_wait(cpid, &status) == cpid) reaped = 1;
    }
    while (obs_poll(&ev) == 1) ctx_push_observation(&ev);   /* final drain */

    sutra_context_t ctx;
    ctx_get_summary(&ctx);
    print("[sutra] ctx syscalls="); print_num(ctx.recent_syscall_count);
    print(" file_opens="); print_num(ctx.recent_file_opens);
    print(" active_pid="); print_num(ctx.active_app_pid);
    print(" activity='"); print(ctx.recent_activity); print("'\n");

    int obs_ok = (ctx.recent_syscall_count > 0) && reaped;

    if (vision_ok && nochange_ok && obs_ok) print("[sutra] OBSERVE OK\n");
    else print("[sutra] OBSERVE FAIL\n");

    sys_exit(0);
    while (1) {}
}
