/*
 * user/ipc_init.c  ->  INIT.ELF for the Phase 3 IPC block/resume QEMU test.
 *
 * The SENDER half of the exit criterion. The kernel spawns this as the first
 * ring-3 process (/INIT.ELF). It:
 *   1. spawns the receiver (/CHILD.ELF = ipc_recv.elf) in a SEPARATE address
 *      space, proving this is genuine cross-process IPC (isolation preserved:
 *      neither process maps the other's memory; the kernel copies the payload
 *      in/out via copy_from_user/copy_to_user);
 *   2. busy-spins in ring 3 with interrupts enabled, so the preemptive timer
 *      schedules the receiver, which reaches ipc_recv on the empty channel and
 *      BLOCKS *first* (kernel: "ipc-recv-block"). Sending only after this is what
 *      makes the block genuinely fire. If we sent too early the receiver would
 *      find the message already queued and never block -- the integration test
 *      asserts the block marker is present AND precedes this send, so a mistimed
 *      send FAILS the test rather than passing falsely;
 *   3. sends the message on channel 0 (wakes the blocked receiver);
 *   4. sys_wait()s the receiver -- itself blocking on the same proven halt-spin
 *      discipline -- and confirms it exited 77 (message verified intact).
 *
 * Freestanding raw `int 0x80`; print()/print_num() idioms copied from
 * user/sutra_test.c (known to build+link under USER_CFLAGS).
 */

#include <stdint.h>

static inline void print(const char *msg) {
    int len = 0;
    while (msg[len]) len++;
    int64_t ret;
    __asm__ volatile("int $0x80" : "=a"(ret) : "a"(1), "D"(1), "S"(msg), "d"(len));
}

static inline void print_num(int n) {
    if (n < 0) { print("-"); n = -n; }
    char buf[16];
    int i = 14;
    buf[15] = 0;
    if (n == 0) buf[i--] = '0';
    while (n > 0) { buf[i--] = (n % 10) + '0'; n /= 10; }
    print(&buf[i + 1]);
}

static inline int64_t sys_spawn(const char *path) {
    int64_t ret;
    __asm__ volatile("int $0x80" : "=a"(ret) : "a"(2), "D"(path) : "memory");
    return ret;
}

static inline int64_t sys_ipc_send(unsigned ch, const void *buf, unsigned len) {
    int64_t ret;
    __asm__ volatile("int $0x80"
                     : "=a"(ret)
                     : "a"(9), "D"(ch), "S"(buf), "d"(len)
                     : "memory");
    return ret;
}

static inline int64_t sys_wait(int pid, int *status) {
    int64_t ret;
    __asm__ volatile("int $0x80" : "=a"(ret) : "a"(3), "D"(pid), "S"(status) : "memory");
    return ret;
}

static inline void sys_exit(int code) {
    __asm__ volatile("int $0x80" : : "a"(60), "D"(code));
}

#define IPC_MSG   "SUTRA-IPC-PING"
#define IPC_MSGN  14

void _start(void) {
    print("[ipc-init] ring3 sender up; spawning receiver /CHILD.ELF\n");

    int rpid = (int)sys_spawn("/CHILD.ELF");
    if (rpid <= 0) {
        print("[ipc-init] FAIL: could not spawn receiver\n");
        sys_exit(1);
        for (;;) { }
    }
    print("[ipc-init] receiver spawned, pid=");
    print_num(rpid);
    print("\n");

    /* Give the receiver time to be scheduled and block on the empty channel
     * BEFORE we send. We spin on a volatile counter so -O2 cannot elide the loop;
     * the timer preempts this ring-3 spin (IF=1) and runs the receiver, which
     * blocks. A generous count spans many timer ticks under TCG. */
    for (volatile unsigned long i = 0; i < 300000000UL; i++) { }

    print("[ipc-init] delivering message on channel 0\n");
    int64_t sent = sys_ipc_send(0, IPC_MSG, IPC_MSGN);
    print("[ipc-init] ipc_send returned ");
    print_num((int)sent);
    print("\n");

    int status = -1;
    int w = (int)sys_wait(rpid, &status);
    print("[ipc-init] receiver reaped pid=");
    print_num(w);
    print(" status=");
    print_num(status);
    print("\n");

    if (w == rpid && sent == IPC_MSGN && status == 77) {
        print("[ipc-init] IPC-BLOCK-RESUME OK\n");
    } else {
        print("[ipc-init] IPC-BLOCK-RESUME FAIL\n");
    }

    sys_exit(0);
    for (;;) { }
}
