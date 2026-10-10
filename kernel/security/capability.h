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
/*
 * CAP_AI: may move frames over the AI host bridge (SYS_AI_SEND 17, SYS_AI_RECV
 * 18). Deliberately its OWN bit and NOT in CAP_BASELINE: reaching the model is a
 * distinct authority from anything an ordinary program does, so no process gains
 * it by default — only a policy row grants it. Note what this bit is NOT: it does
 * not authorize any ACTION the model proposes. A frame carrying "write this file"
 * still travels the normal path — ai_validate_action() in ring 3, then the
 * per-syscall capability check here — so an /AI_SVC.ELF holding CAP_AI but not
 * CAP_FS_WRITE cannot write a file no matter what the model emits. "AI-generated
 * intent is never itself authorization" is enforced by that separation.
 */
#define CAP_AI        (1ULL << 7)  /* SYS_AI_SEND / SYS_AI_RECV (host bridge)        */
#define CAP_INPUT     (1ULL << 8)  /* SYS_READ_EVENT (keyboard/mouse)                */
/*
 * CAP_NET: network egress — SYS_SOCKET/CONNECT/SEND/RECV/DNS_RESOLVE/CLOSE
 * (30-35). Its OWN bit and deliberately NOT in CAP_BASELINE: reaching off the
 * machine is a distinct, exfiltration-sensitive authority (exactly like CAP_AI),
 * so no ordinary program gets it by default — only a policy row grants it. Before
 * this bit existed the net syscalls were ungated (cap 0), i.e. every process could
 * open sockets; minting CAP_NET closes that hole. INIT holds it via CAP_ALL.
 */
#define CAP_NET       (1ULL << 9)  /* SYS_SOCKET..SYS_SOCKET_CLOSE (30-35)           */
/*
 * CAP_POWER: halt the whole machine — SYS_POWEROFF (40). Its OWN bit and
 * deliberately NOT in CAP_BASELINE: powering off is a system-wide, denial-of-
 * service-shaped authority no ordinary program should hold, so before this bit
 * existed SYS_POWEROFF was ungated (cap 0) and any ring-3 process could halt the
 * box. INIT holds it via CAP_ALL. It is pointedly withheld from /AI_SVC.ELF (see
 * the policy row): the AI service must never be able to power off the machine —
 * "AI-generated intent is never itself authorization" applies most sharply here.
 */
#define CAP_POWER     (1ULL << 10) /* SYS_POWEROFF (40)                             */

/* Full authority of the trusted root process (the kernel-spawned INIT). Granted
 * structurally in kernel_main (not via the path policy): INIT is trusted because
 * the kernel itself launched it, not because of what its path is named. */
#define CAP_ALL       (CAP_CONSOLE | CAP_PROC | CAP_FB | CAP_IPC | CAP_OBS | \
                       CAP_FS_READ | CAP_FS_WRITE | CAP_AI | CAP_INPUT | CAP_NET | \
                       CAP_POWER)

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
