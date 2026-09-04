/*
 * user/cap_child.c  ->  CHILD.ELF for the Phase 5 capability-enforcement QEMU test.
 *
 * A BASELINE ring-3 process (its caps come from policy_caps_for_path("/CHILD.ELF")
 * & parent = CAP_BASELINE = CONSOLE|IPC|OBS|FS_READ). It proves the kernel
 * capability layer is REAL and NON-BYPASSABLE by exercising both sides:
 *
 *   HELD capability works:   sys_write (needs CAP_CONSOLE, which baseline HOLDS)
 *                            succeeds and returns the byte count.
 *   MISSING capability denied: sys_mmap_fb (needs CAP_FB, which baseline LACKS)
 *                            is refused by the dispatcher with -EPERM, and the
 *                            kernel emits an "[audit] deny ... sys=4 ..." record.
 *
 * This is raw `int 0x80` with no library in between (same shape as user/child.c),
 * so the denial cannot be a userspace-library artifact — it can ONLY come from
 * the kernel chokepoint. Exit code carries the verdict the parent reads back:
 *     88  console write succeeded AND framebuffer map was denied   (PASS)
 *     44  either the held cap failed or the missing cap was NOT denied (FAIL)
 *
 * Note: we deliberately pick sys_mmap_fb (not sys_spawn) as the denied call — a
 * denied spawn is harmless, but a WRONGLY-ALLOWED spawn of this same image would
 * recurse, so mmap_fb keeps a would-be enforcement regression from fork-bombing
 * the test; it just fails cleanly instead.
 */

#include <stdint.h>

static inline int64_t sys_write(const char *msg, int len) {
    int64_t ret;
    __asm__ volatile("int $0x80" : "=a"(ret) : "a"(1), "D"(1), "S"(msg), "d"(len) : "memory");
    return ret;
}

static inline int slen(const char *s) { int n = 0; while (s[n]) n++; return n; }
static inline int64_t print(const char *msg) { return sys_write(msg, slen(msg)); }

static inline int64_t sys_mmap_fb(void) {
    int64_t ret;
    __asm__ volatile("int $0x80" : "=a"(ret) : "a"(4) : "memory");
    return ret;
}

static inline void sys_exit(int code) {
    __asm__ volatile("int $0x80" : : "a"(60), "D"(code));
}

void _start(void) {
    /* HELD capability: CAP_CONSOLE. If this were denied we'd get ret<0 and no
     * output; a positive byte count proves the held-capability path works. */
    int64_t w = print("[cap-child] up (baseline caps); this write proves CAP_CONSOLE is held\n");
    int write_ok = (w > 0);

    /* MISSING capability: CAP_FB. The dispatcher must refuse this with -EPERM
     * (BUDDY_EPERM=1 -> ret==-1) BEFORE running sys_mmap_fb, and log [audit] deny. */
    int64_t fb = sys_mmap_fb();
    int denied = (fb < 0);

    if (denied) {
        print("[cap-child] sys_mmap_fb was DENIED (no CAP_FB) as required\n");
    } else {
        print("[cap-child] BUG: sys_mmap_fb was ALLOWED without CAP_FB\n");
    }

    if (write_ok && denied) {
        sys_exit(88);   /* held cap worked, missing cap denied */
    } else {
        sys_exit(44);   /* enforcement broken */
    }
    for (;;) { }
}
