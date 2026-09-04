/*
 * kernel/security/capability.h — the OS capability layer (roadmap v0.8).
 *
 * The kernel-enforced authorization boundary between what a ring-3 process
 * REQUESTS (a syscall) and what the kernel will actually DO on its behalf.
 * Enforced at the single syscall chokepoint (syscall_dispatch), which a ring-3
 * program cannot bypass — a userspace-library check would be meaningless because
 * any program can issue a raw `int 0x80` (user/child.c already does exactly that,
 * with no library in sight). This realizes two standing project invariants:
 *   - "authorization must be explicit and cannot be inferred" (ADR-0016), and
 *   - "AI-generated intent is never itself authorization"
 *     (docs/architecture) — i.e. the AI/tool layer holds NO capabilities; the
 *     OS decides, below the model. The pipeline is: capability -> policy ->
 *     check -> execute -> audit.
 *
 * Granularity is PER-SYSCALL-CLASS (not per-argument): a process holds a
 * capability bitmask, each syscall requires a fixed capability, and the
 * dispatcher denies (-EPERM) + audits any syscall whose capability the caller
 * lacks. ponytail: per-syscall granularity is the floor a real capability
 * system needs; per-argument policy (gate file-open by O_CREAT/O_WRONLY, a path
 * allow-list, fd-level rights) is the upgrade path and layers on top of this
 * without changing the enforcement point.
 *
 * Zero hardware dependency by design (only <stdint.h>) so it is host-testable,
 * same discipline as process.c/thread.c/channel.c — see tests/kernel/
 * test_capability.c.
 */

#ifndef BUDDY_CAPABILITY_H
#define BUDDY_CAPABILITY_H

#include <stdint.h>

/* Capability bits. A process's authority is the OR of the bits it holds. */
#define CAP_CONSOLE   (1ULL << 0)  /* SYS_WRITE (fd 1 -> serial console)            */
#define CAP_PROC      (1ULL << 1)  /* SYS_SPAWN, SYS_WAIT (create / reap processes) */
#define CAP_FB        (1ULL << 2)  /* framebuffer + shm + input: SYS 4,5,6,7,8      */
#define CAP_IPC       (1ULL << 3)  /* SYS_IPC_SEND, SYS_IPC_RECV                     */
#define CAP_OBS       (1ULL << 4)  /* SYS_OBS_POLL (observation ring)               */
#define CAP_FS_READ   (1ULL << 5)  /* SYS_FILE_OPEN / READ / CLOSE                   */
#define CAP_FS_WRITE  (1ULL << 6)  /* SYS_FILE_WRITE                                 */

/* Full authority of the trusted root process (the kernel-spawned INIT). Granted
 * structurally in kernel_main (not via the path policy): INIT is trusted because
 * the kernel itself launched it, not because of what its path is named. */
#define CAP_ALL       (CAP_CONSOLE | CAP_PROC | CAP_FB | CAP_IPC | CAP_OBS | \
                       CAP_FS_READ | CAP_FS_WRITE)

/* Baseline authority a user-spawned process gets by DEFAULT policy: a normal app
 * may talk to the console, use IPC, poll observation, and READ files — but may
 * NOT spawn children, WRITE files, or touch the framebuffer. Least privilege:
 * anything beyond this must be granted explicitly by policy, never inferred. */
#define CAP_BASELINE  (CAP_CONSOLE | CAP_IPC | CAP_OBS | CAP_FS_READ)

/*
 * Capability required to execute syscall number `sysno`. Returns 0 for syscalls
 * that need no capability — SYS_YIELD (16) and SYS_EXIT (60): a process may
 * always yield or terminate — and for unknown numbers (the dispatcher returns
 * -ENOSYS for those on its own; gating them here would just mask that). Pure.
 */
uint64_t cap_required_for_syscall(uint64_t sysno);

/*
 * The POLICY: the initial capability set granted to a freshly user-spawned image,
 * keyed by its path. Default is CAP_BASELINE (least privilege). Explicit,
 * table-driven, inspectable — the kernel never infers extra authority from
 * anything the caller says. Pure. NOTE: sys_spawn intersects this result with
 * the PARENT's own caps, so a process can never confer authority it does not
 * itself hold (no privilege escalation via spawn).
 */
uint64_t policy_caps_for_path(const char *path);

#endif /* BUDDY_CAPABILITY_H */
