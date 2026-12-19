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
    case 6:  return CAP_INPUT;     /* SYS_READ_EVENT                  */
    case 7:  return CAP_FB;        /* SYS_SHM_CREATE                  */
    case 8:  return CAP_FB;        /* SYS_SHM_MAP                     */
    case 9:  return CAP_IPC;       /* SYS_IPC_SEND                    */
    case 10: return CAP_IPC;       /* SYS_IPC_RECV                    */
    case 11: return CAP_OBS;       /* SYS_OBS_POLL                    */
    case 12: return CAP_FS_READ;   /* SYS_FILE_OPEN                   */
    case 13: return CAP_FS_READ;   /* SYS_FILE_READ                   */
    case 14: return CAP_FS_WRITE;  /* SYS_FILE_WRITE                  */
    case 15: return CAP_FS_READ;   /* SYS_FILE_CLOSE (fd you opened)  */
    case 17: return CAP_AI;        /* SYS_AI_SEND (host bridge)       */
    case 18: return CAP_AI;        /* SYS_AI_RECV (host bridge)       */
    /* v0.8 Phase 7 self-knowledge. Both reuse an EXISTING bit rather than minting
     * one, because each is the same KIND of authority as the call it sits beside:
     * reading the process table is observation, listing a directory is filesystem
     * reading. Both bits are already in CAP_BASELINE, so this deliberately does not
     * change what any program is allowed to do — including /AI_SVC.ELF, whose
     * policy row needs no edit. Phase 5 is untouched by design. */
    case 19: return CAP_OBS;       /* SYS_PROC_STAT (process table)   */
    case 20: return CAP_FS_READ;   /* SYS_DIR_LIST  (directory names) */
    case 21: return CAP_FS_READ;   /* SYS_FILE_SEEK (read-file cursor)    */
    case 22: return CAP_PROC;      /* SYS_PROC_KILL (cancel owned child)   */
    /* v0.8 desktop: non-blocking IPC for poll loops. Same authority KIND as the
     * blocking 9/10 (they share the channel table), so the same CAP_IPC bit — this
     * grants no process anything it could not already do over 9/10. */
    case 44: return CAP_IPC;       /* SYS_IPC_TRY_SEND (non-blocking) */
    case 45: return CAP_IPC;       /* SYS_IPC_TRY_RECV (non-blocking) */
    case 46: return CAP_FS_WRITE;  /* SYS_MKDIR (create a directory)  */
    case 49: return CAP_FS_WRITE;  /* SYS_UNLINK (remove file/empty dir) */
    case 50: return CAP_FS_WRITE;  /* SYS_RENAME (relink / move)      */
    case 52: return CAP_FB;        /* SYS_DISPLAY_POLL (resize display) */
    case 53: return CAP_FB;        /* SYS_DISPLAY_SET_MODE (explicit mode) */
    case 54: return CAP_FB;        /* SYS_DISPLAY_MODES (negotiated list) */
    /* v0.8 Milestone 2: network egress. The net syscalls were previously ungated
     * (fell to default:0), so any process could open a socket — the same laxity
     * CAP_AI/CAP_FS_WRITE do not permit. CAP_NET closes that: egress is now an
     * explicit, per-path authority. INIT holds it via CAP_ALL, /AI_SVC.ELF via its
     * policy row (web.fetch). All six map to the one bit — egress is egress. */
    case 30: case 31: case 32:
    case 33: case 34: case 35: return CAP_NET; /* SOCKET/CONNECT/SEND/RECV/DNS/CLOSE */
    /* SYS_POWEROFF halts the whole machine. Previously ungated (fell to default:0),
     * so any ring-3 process could DoS the box with one `int 0x80`. CAP_POWER makes
     * it explicit: INIT holds it via CAP_ALL, /AI_SVC.ELF pointedly does not. */
    case 40: return CAP_POWER;     /* SYS_POWEROFF (halt)             */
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
    /* Phase 4.4 display-negotiation proof payload (see
     * tests/integration/display_modes_qemu_test.py). CAP_FB so it can query the
     * negotiated mode list and apply a mode over the ring-3 syscalls; nothing
     * more. Still intersected with the spawner's own caps, as always. */
    { "/DISPLAY.ELF", CAP_BASELINE | CAP_FB },
    /*
     * The AI service (Phase 7). It needs the bridge (CAP_AI); it needs to
     * actually PERFORM the tools it dispatches — writing files, spawning builds
     * (CAP_FS_WRITE, CAP_PROC); and it needs the framebuffer, because SUTRA
     * Vision reads real pixels and `system.screen` is a registered tool whose
     * declared requirement is CAP_FB. Every bit here is one a registered tool
     * demands; none is speculative.
     *
     * The sharp edge, stated rather than hidden: capability granularity is
     * per-syscall-class (see capability.h), so CAP_FB also covers SYS_READ_EVENT
     * — input events. The AI service therefore *could* read input, though no
     * registered tool exposes that, so nothing the model emits can reach it; only
     * the service's own trusted code could. Narrowing this needs a separate
     * CAP_INPUT bit, which is the upgrade path, not a Phase 7 change.
     *
     * And the blunt consequence of that granularity: with only 8 bits in existence,
     * the union of what the registered tools demand is numerically CAP_ALL. Read
     * this row as "full authority of a trusted service, bounded per syscall", not
     * as fine-grained isolation of the AI from the rest of the machine — it is not
     * that yet, and test_capability.c asserts the identity so the claim cannot rot
     * into a comfortable one.
     *
     * This row is a CEILING, not a grant of whatever a model asks for: every
     * action still passes ai_validate_action() in ring 3 and then the per-syscall
     * check in syscall_dispatch.
     */
    { "/AI_SVC.ELF", CAP_BASELINE | CAP_AI | CAP_FS_WRITE | CAP_PROC | CAP_FB | CAP_NET },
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
