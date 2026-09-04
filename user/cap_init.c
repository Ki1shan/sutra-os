/*
 * user/cap_init.c  ->  INIT.ELF for the Phase 5 capability-enforcement QEMU test.
 *
 * The kernel spawns this as the first ring-3 process and grants it CAP_ALL
 * structurally (kernel_main), because the kernel itself launched it — trust is
 * structural, not inferred from the path. It then spawns a BASELINE child
 * (/CHILD.ELF = cap_child.elf), whose reduced authority the kernel derives from
 * policy_caps_for_path("/CHILD.ELF") & parent-caps, and reads back the child's
 * verdict via sys_wait:
 *     88  child confirmed a held capability worked AND a missing one was denied
 *     else FAIL.
 *
 * INIT itself never trips a denial (it holds CAP_ALL) — its own successful
 * sys_spawn/sys_wait alongside the child's denial is the contrast that shows the
 * check is per-process authority, not a blanket block. Freestanding raw
 * `int 0x80`; idioms mirror user/ipc_init.c.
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

static inline int64_t sys_wait(int pid, int *status) {
    int64_t ret;
    __asm__ volatile("int $0x80" : "=a"(ret) : "a"(3), "D"(pid), "S"(status) : "memory");
    return ret;
}

static inline void sys_exit(int code) {
    __asm__ volatile("int $0x80" : : "a"(60), "D"(code));
}

void _start(void) {
    print("[cap-init] up (CAP_ALL); spawning baseline /CHILD.ELF\n");

    int cpid = (int)sys_spawn("/CHILD.ELF");   /* INIT holds CAP_PROC -> allowed */
    if (cpid <= 0) {
        print("[cap-init] FAIL: could not spawn child\n");
        sys_exit(1);
        for (;;) { }
    }
    print("[cap-init] child spawned, pid=");
    print_num(cpid);
    print("\n");

    int status = -1;
    int w = (int)sys_wait(cpid, &status);      /* INIT holds CAP_PROC -> allowed */
    print("[cap-init] child reaped pid=");
    print_num(w);
    print(" status=");
    print_num(status);
    print("\n");

    if (w == cpid && status == 88) {
        print("[cap-init] CAP-ENFORCE OK\n");
    } else {
        print("[cap-init] CAP-ENFORCE FAIL\n");
    }

    sys_exit(0);
    for (;;) { }
}
