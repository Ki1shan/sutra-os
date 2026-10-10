/*
 * user/ai_init.c  ->  INIT.ELF for the Phase 7 step-5 AI-service QEMU test.
 *
 * A launcher, and deliberately nothing more. The kernel grants INIT CAP_ALL
 * structurally (it launched it), so if the AI service RAN as INIT its authority
 * would come from that structural grant and the policy row for "/AI_SVC.ELF" would
 * never be exercised. Spawning it instead makes the kernel compute
 * policy_caps_for_path("/AI_SVC.ELF") & parent_caps, which is how a real SUTRA
 * service gets its authority — the thing Phase 5 built and this phase must not
 * bypass.
 *
 * Reports the service's REAL exit status from sys_wait: 77 = the host closed the
 * session cleanly, 33 = the service itself failed. This process asserts nothing
 * about the AI; it only says which of those actually came back.
 *
 * Freestanding raw `int 0x80`, idioms mirror user/cap_init.c.
 */

#include <stdint.h>

static void print(const char *msg)
{
    int len = 0;
    while (msg[len]) { len++; }
    int64_t ret;
    __asm__ volatile("int $0x80" : "=a"(ret) : "a"(1), "D"(1), "S"(msg), "d"(len) : "memory");
    (void)ret;
}

static void print_num(int n)
{
    if (n < 0) { print("-"); n = -n; }
    char buf[16];
    int i = 14;
    buf[15] = 0;
    if (n == 0) { buf[i--] = '0'; }
    while (n > 0) { buf[i--] = (char)('0' + (n % 10)); n /= 10; }
    print(&buf[i + 1]);
}

static inline int64_t sys_spawn(const char *path)
{
    int64_t ret;
    __asm__ volatile("int $0x80" : "=a"(ret) : "a"(2), "D"(path) : "memory");
    return ret;
}

static inline int64_t sys_wait(int pid, int *status)
{
    int64_t ret;
    __asm__ volatile("int $0x80" : "=a"(ret) : "a"(3), "D"(pid), "S"(status) : "memory");
    return ret;
}

static inline void sys_exit(int code)
{
    __asm__ volatile("int $0x80" : : "a"(60), "D"(code) : "memory");
}

void _start(void)
{
    print("\n[ai-init] up (CAP_ALL); spawning /AI_SVC.ELF with POLICY caps\n");
    print("[ai-init] AI-SERVICE START requested\n");

    int pid = (int)sys_spawn("/AI_SVC.ELF");
    if (pid <= 0) {
        print("[ai-init] AI-SERVICE FAIL (spawn refused, kernel returned ");
        print_num(pid);
        print(")\n");
        sys_exit(1);
        for (;;) { }
    }
    print("[ai-init] service pid=");
    print_num(pid);
    print("\n");

    int status = -1;
    int w = (int)sys_wait(pid, &status);
    print("[ai-init] service exited pid=");
    print_num(w);
    print(" status=");
    print_num(status);
    print("\n");

    /* 77 is the service's own "the host closed the session cleanly" verdict. This
     * launcher forwards it; it does not decide it. */
    if (w == pid && status == 77) {
        print("[ai-init] AI-SERVICE REPORTED OK\n");
    } else {
        print("[ai-init] AI-SERVICE REPORTED FAIL\n");
    }
    print("[ai-init] AI-SERVICE SHUTDOWN observed\n");

    sys_exit(0);
    for (;;) { }
}
