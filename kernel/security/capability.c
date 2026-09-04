/*
 * kernel/security/capability.c — pure capability/policy logic. See capability.h.
 *
 * Deliberately free of any hardware or kernel-state dependency (only its own
 * header + <stdint.h>), so the entire authorization decision is host-testable in
 * isolation (tests/kernel/test_capability.c). The ENFORCEMENT — reading the
 * caller's process, denying with -EPERM, emitting the [audit] record — lives at
 * the syscall chokepoint in syscall.c, which calls these two pure functions.
 */

#include "capability.h"

uint64_t cap_required_for_syscall(uint64_t sysno)
{
    /* Keyed by the syscall numbers the dispatcher switches on (see syscall.c).
     * SYS_YIELD (16) and SYS_EXIT (60) require nothing: a process may always
     * yield the CPU or terminate itself. Unknown numbers require nothing here so
     * the dispatcher's own -ENOSYS path handles them (don't mask it with -EPERM). */
    switch (sysno) {
    case 1:  return CAP_CONSOLE;   /* SYS_WRITE                       */
    case 2:  return CAP_PROC;      /* SYS_SPAWN                       */
    case 3:  return CAP_PROC;      /* SYS_WAIT                        */
    case 4:  return CAP_FB;        /* SYS_MMAP_FB                     */
    case 5:  return CAP_FB;        /* SYS_GET_FB_INFO                 */
    case 6:  return CAP_FB;        /* SYS_READ_EVENT                  */
    case 7:  return CAP_FB;        /* SYS_SHM_CREATE                  */
    case 8:  return CAP_FB;        /* SYS_SHM_MAP                     */
    case 9:  return CAP_IPC;       /* SYS_IPC_SEND                    */
    case 10: return CAP_IPC;       /* SYS_IPC_RECV                    */
    case 11: return CAP_OBS;       /* SYS_OBS_POLL                    */
    case 12: return CAP_FS_READ;   /* SYS_FILE_OPEN                   */
    case 13: return CAP_FS_READ;   /* SYS_FILE_READ                   */
    case 14: return CAP_FS_WRITE;  /* SYS_FILE_WRITE                  */
    case 15: return CAP_FS_READ;   /* SYS_FILE_CLOSE (fd you opened)  */
    default: return 0;             /* 16 YIELD, 60 EXIT, unknown      */
    }
}

/* Local, freestanding string equality — the kernel build links no libc, and this
 * keeps the policy pure/host-identical. Compares up to a NUL in either operand. */
static int streq(const char *a, const char *b)
{
    while (*a && (*a == *b)) { a++; b++; }
    return *a == *b;
}

/*
 * The policy table: explicit, path-keyed grants consulted before the default.
 * This is the one place authority is DECLARED, so it is auditable at a glance —
 * exactly the "authorization must be explicit and cannot be inferred" invariant.
 * A path not listed here gets CAP_BASELINE (least privilege). Add a row to grant
 * a specific trusted image more; you can never grant here what makes a child more
 * privileged than its parent, because sys_spawn intersects this with the parent's
 * caps.
 */
static const struct { const char *path; uint64_t caps; } g_policy[] = {
    /* A policy-trusted helper: allowed to manage processes (spawn/wait) on top of
     * the baseline. Demonstrates per-path elevation is real, not decorative. */
    { "/PRIV.ELF", CAP_BASELINE | CAP_PROC },
};

uint64_t policy_caps_for_path(const char *path)
{
    if (path) {
        for (unsigned i = 0; i < sizeof(g_policy) / sizeof(g_policy[0]); i++) {
            if (streq(path, g_policy[i].path)) return g_policy[i].caps;
        }
    }
    return CAP_BASELINE; /* default: least privilege */
}
