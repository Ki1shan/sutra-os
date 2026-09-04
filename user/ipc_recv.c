/*
 * user/ipc_recv.c  ->  CHILD.ELF for the Phase 3 IPC block/resume QEMU test.
 *
 * The RECEIVER half of the exit criterion: "A real ring-3 process blocks on IPC
 * and later resumes correctly after another process delivers the message, with
 * no stale/corrupted execution context and no kernel corruption."
 *
 * Spawned by ipc_init.elf (INIT.ELF, the sender) in a DIFFERENT address space.
 * It calls ipc_recv(channel 0) on an EMPTY channel, so it genuinely BLOCKS
 * (kernel emits "[lifecycle] ipc-recv-block ..."), is scheduled away, and is only
 * resumed once the sender delivers the message (kernel emits "ipc-recv-wake ...").
 * On resume it proves its execution context is intact by checking the delivered
 * bytes match EXACTLY, then exits with a distinctive code the sender reads back
 * via sys_wait:
 *     77  message received intact after block/resume  (PASS)
 *     66  wrong length or corrupted bytes             (FAIL)
 *
 * Freestanding, raw `int 0x80` — same shape as user/child.c / user/sutra_test.c,
 * no libc, no wallpaper asset. The print() length-by-loop idiom is copied
 * verbatim from user/sutra_test.c, which is known to compile+link cleanly under
 * USER_CFLAGS (a plain fixed strlen would be lowered to a libc call that is not
 * linked in this freestanding binary).
 */

#include <stdint.h>

static inline void print(const char *msg) {
    int len = 0;
    while (msg[len]) len++;
    int64_t ret;
    __asm__ volatile("int $0x80" : "=a"(ret) : "a"(1), "D"(1), "S"(msg), "d"(len));
}

static inline int64_t sys_ipc_recv(unsigned ch, void *buf, unsigned maxlen) {
    int64_t ret;
    __asm__ volatile("int $0x80"
                     : "=a"(ret)
                     : "a"(10), "D"(ch), "S"(buf), "d"(maxlen)
                     : "memory");
    return ret;
}

static inline void sys_exit(int code) {
    __asm__ volatile("int $0x80" : : "a"(60), "D"(code));
}

/* The message contract, shared with user/ipc_init.c. 14 payload bytes, compared
 * exactly (the channel copies exactly len bytes; the buffer is NOT NUL-terminated
 * by the kernel, so we compare a fixed count, never strlen). */
#define IPC_MSG   "SUTRA-IPC-PING"
#define IPC_MSGN  14

void _start(void) {
    char buf[64];
    for (int i = 0; i < 64; i++) buf[i] = 0;

    print("[ipc-recv] ring3 receiver up; calling ipc_recv(ch=0) on empty channel (will block)\n");

    int64_t n = sys_ipc_recv(0, buf, sizeof buf);

    /* If we reach here, we were blocked and then resumed with a valid context. */
    print("[ipc-recv] resumed from ipc_recv\n");

    int ok = (n == IPC_MSGN);
    if (ok) {
        /* Auto-sized to 15 (14 payload bytes + NUL); we compare only the 14
         * payload bytes, so the trailing NUL is never examined. */
        static const char expect[] = IPC_MSG;
        for (int i = 0; i < IPC_MSGN; i++) {
            if (buf[i] != expect[i]) { ok = 0; break; }
        }
    }

    if (ok) {
        print("[ipc-recv] MATCH: message intact after block/resume\n");
        sys_exit(77);
    } else {
        print("[ipc-recv] MISMATCH: wrong length or corrupted payload\n");
        sys_exit(66);
    }

    for (;;) { }
}
