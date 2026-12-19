/*
 * kernel/arch/x86_64/cpu/syscall.h
 *
 * v0.4 F-D: the system-call boundary — the real, first purpose of the DPL-3
 * `int 0x80` doorway that F-C proved the CPU mechanics of.
 *
 * F-C reached ring 3 and returned via an int 0x80 whose handler (ring3_return)
 * did NOT interpret a syscall number: it unconditionally longjmp'd back to the
 * kernel. That was explicitly the SEED of F-D (see the F-C usermode.h note).
 * F-D replaces that single-purpose handler with a real dispatcher behind the
 * SAME gate: rax = syscall number, arguments in registers (System V order),
 * and two concrete syscalls — sys_write and sys_exit. The gate is not rebuilt;
 * only its handler is generalized. F-C's proof of the privilege transition is
 * preserved in git history (commit 3eba3fb); this is a root-cause progression,
 * not throwaway scaffolding.
 *
 * SCOPE (deliberately minimal, honest):
 *   - Two syscalls only: SYS_WRITE (to the serial console, fd 1) and SYS_EXIT.
 *     No file descriptors beyond stdout, no process table, no real fd layer —
 *     those are F-E / v0.5 concerns. This is the smallest ABI that proves a
 *     ring-3 program can (a) ask the kernel to act on its behalf with a
 *     validated pointer, and (b) voluntarily terminate its excursion.
 *   - Runs the F-C single-shot excursion model: interrupts masked, one user
 *     program, one static resume slot. A reentrant, per-thread syscall path is
 *     F-E/F-F work.
 *
 * The dispatcher (syscall_dispatch) is plain C and IS partly host-testable in
 * spirit — but its real value is the user-pointer validation, which lives in
 * the VMM (vmm_range_user_accessible) whose pure arithmetic half
 * (user_range_pages) IS host-tested (tests/kernel/test_vmm.c). The privileged
 * entry/exit (syscall_entry, ring3_switch.asm) is proven only by a real QEMU
 * boot via usermode_selftest(), the same standing boundary as every other
 * piece of privileged asm here.
 */

#ifndef BUDDY_SYSCALL_H
#define BUDDY_SYSCALL_H

#include <stdint.h>

/* ---- ABI: syscall numbers (rax) ---------------------------------------- */
/* Numbers mirror the Linux x86_64 convention (write=1, exit=60) purely so the
 * values are familiar and unsurprising; nothing here depends on Linux, and the
 * set is intentionally tiny. */
#define SYS_WRITE 1ULL
#define SYS_EXIT  60ULL

/* Cooperative CPU yield hint from ring 3 (chosen free number, outside the 2..15
 * block the dispatcher already uses and distinct from write/exit). The desktop
 * compositor calls it once per render iteration. Under the timer-driven
 * preemptive scheduler this currently returns immediately — the caller is
 * genuinely preempted on the next tick, so the CPU IS shared; a cooperative
 * fast-path switch is deferred until the scheduler's cooperative/preemptive
 * context paths are reconciled (do NOT call context_switch from the syscall
 * path before then — see kernel_main.c's mixing hazard note). */
#define SYS_YIELD 16ULL

/* ---- v0.8 Phase 7: the AI host bridge (COM2). ---------------------------
 * SUTRA's model runs on the HOST; these two calls move opaque frames to and
 * from it. The kernel does not parse, interpret, or trust a frame's contents —
 * see kernel/drivers/ai_bridge.h for why the transport lives here and the
 * meaning lives in ring 3. Both require CAP_AI, which CAP_BASELINE does not
 * include, so no ordinary program can reach the model.
 *
 *   SYS_AI_SEND (17): rdi=buf, rsi=len. Returns bytes written, or negative:
 *                     -EINVAL (len 0 or > AIF_FRAME_MAX), -EFAULT (bad buffer),
 *                     -ENODEV (no COM2 attached), -EIO (short write).
 *   SYS_AI_RECV (18): rdi=buf, rsi=cap. Returns frame length, 0 if no frame is
 *                     ready (poll again), or negative: -EINVAL, -EFAULT,
 *                     -ENODEV, -EMSGSIZE (a frame arrived too big for cap).
 * Non-blocking by design: ring 3 polls and yields, so the framer only ever
 * advances inside a syscall and never at interrupt time. */
#define SYS_AI_SEND 17ULL
#define SYS_AI_RECV 18ULL

/* ---- v0.8 Phase 7: real self-knowledge for the AI path -------------------
 * The AI must be able to describe the machine it is running on WITHOUT anything
 * inventing the answer on its behalf. These two calls are the kernel's honest
 * reply to "what is running?" and "what is on the disk?" — before them, the
 * registry had to carry workspace.list and system.inspect as UNIMPLEMENTED,
 * because a tool whose syscall does not exist cannot be given a real answer and
 * must not be given a fabricated one.
 *
 * Both are report-only: neither changes any kernel state, and neither is used for
 * any scheduling or security decision. Both go through the SAME dispatcher
 * capability check as everything else (capability.c):
 *
 *   SYS_PROC_STAT (19): rdi=buf, rsi=byte capacity. Requires CAP_OBS.
 *                       Copies out an array of `struct proc_stat_rec`
 *                       (kernel/proc/procstat.h, PROC_STAT_REC_SIZE bytes each),
 *                       one per LIVE process in the kernel's own process table,
 *                       and returns the number of BYTES written. Returns
 *                       -EINVAL (rsi smaller than one record), -EFAULT (buffer
 *                       not user-writable). A truncating capacity is NOT an
 *                       error: as many whole records as fit are returned, so a
 *                       caller can discover the real count by growing its buffer
 *                       rather than by trusting a number the kernel guessed.
 *   SYS_DIR_LIST  (20): rdi=path, rsi=buf, rdx=byte capacity. Requires
 *                       CAP_FS_READ. Writes NUL-terminated "NAME\0" entries,
 *                       each followed by nothing else, for the directory `path`
 *                       (a mount root — this filesystem is FAT16-root-only, so
 *                       any subdirectory path is -EINVAL, never an empty list),
 *                       and returns the number of BYTES written. Errors:
 *                       -EINVAL (bad/oversized path, or not a mounted
 *                       directory), -EFAULT, -EIO (the volume did not read).
 *                       Sizes are deliberately NOT returned here: sys_file_open
 *                       already reports a file's size, and duplicating it would
 *                       create a second source of truth to keep in agreement.
 */
#define SYS_PROC_STAT 19ULL
#define SYS_DIR_LIST  20ULL
/* SYS_FILE_SEEK (21): rdi=fd, rsi=absolute byte offset. This is required by
 * the native model service to address safetensors tensors without rereading
 * every preceding tensor. The offset is bounded by the existing uint32 VFS
 * file-size ABI, which covers the current 1.19 GiB package. */
#define SYS_FILE_SEEK  21ULL
#define SYS_PROC_KILL  22ULL
/* SYS_UPTIME_MS (23): monotonic milliseconds since timer initialization.
 * This is intentionally capability-free so bounded userspace deadlines use
 * the kernel's calibrated PIT clock rather than guessing the TSC frequency. */
#define SYS_UPTIME_MS   23ULL

/* Upper bound on a SYS_DIR_LIST path, including the NUL. A guard on the
 * copy_from_user staging buffer, not a filesystem limit: mount prefixes are at
 * most VFS_PREFIX_MAX and the only real argument is "/". */
#define SYSCALL_DIRPATH_MAX 512ULL

/* The only file descriptor F-D understands: standard output -> serial. */
#define SYSCALL_STDOUT_FD 1ULL

/* The DPL-3 software-interrupt vector the syscall ABI lives behind. Same value
 * F-C used for its return doorway (RING3_DOORWAY_VECTOR); F-D owns it now. */
#define SYSCALL_VECTOR 0x80

/* Upper bound on a single sys_write byte count. A guard, not a real limit:
 * F-D's user program writes ~32 bytes. Rejecting an absurd length keeps the
 * page-range validation loop bounded and catches a garbage rdx early. */
#define SYSCALL_WRITE_MAX 4096ULL

/* ---- dispatcher verdict (returned by syscall_dispatch to syscall_entry) - */
/* syscall_entry (asm) branches on this: RESUME -> restore the user GPRs and
 * iretq back to ring 3 (the syscall returned a value the user continues with);
 * TERMINATE -> abandon ring 3 and longjmp back into ring3_enter's caller. */
#define SYSCALL_RESUME    0
#define SYSCALL_TERMINATE 1

/* ---- ABI: error returns (negative, placed in rax) ---------------------- */
/* System V userspace expects a syscall to return -errno on failure; the value
 * lands in the frame's rax slot and is delivered to ring 3 by the resume path.
 * F-D's own user program never trips these (it passes valid arguments), but the
 * ABI is defined correctly so the guard paths are real, not decorative. */
#define BUDDY_EPERM  1  /* operation not permitted: caller lacks the required capability (v0.8) */
#define BUDDY_EBADF  9  /* bad file descriptor (fd != stdout) */
#define BUDDY_EIO    5  /* device accepted fewer bytes than asked (v0.8 AI bridge) */
#define BUDDY_ENODEV 19 /* device absent: no COM2 attached to the AI bridge (v0.8) */
#define BUDDY_EFAULT 14 /* buffer not entirely in ring-3-accessible memory */
#define BUDDY_EINVAL 22 /* invalid argument (e.g. length past SYSCALL_WRITE_MAX) */
#define BUDDY_ENOSYS 38 /* unknown syscall number */
#define BUDDY_EMSGSIZE 90 /* a whole frame arrived but the caller's buffer is smaller */

/* ---- v0.4 F-F: page-fault error-code bits (Intel SDM Vol.3 §4.7) -------- */
/* The 32-bit error code the CPU pushes for a #PF. Defined here because F-F's
 * controlled-termination path (syscall_handle_user_fault) and the separation
 * self-test's assertions (usermode.c) both classify faults by these bits, and
 * both compilation units already include this header. */
#define PF_PRESENT (1ULL << 0) /* 0 = non-present page, 1 = protection violation */
#define PF_WRITE   (1ULL << 1) /* 1 = the access was a write */
#define PF_USER    (1ULL << 2) /* 1 = fault taken while CPL == 3 (user mode) */
#define PF_RSVD    (1ULL << 3) /* 1 = a reserved bit was set in a paging structure */
#define PF_INSTR   (1ULL << 4) /* 1 = instruction fetch (NX violation when NXE=1) */

/* ---- v0.4 F-F: controlled ring-3 fault termination --------------------- */
/*
 * ring3_set_active(1) brackets a ring-3 excursion; ring3_set_active(0) closes
 * it. While active, a fault taken in ring 3 (PF_USER set) that the VMM cannot
 * service is converted by the vector-14 handler (idt.c) into a controlled
 * termination of the faulting "process" — the kernel survives — instead of the
 * fatal report-and-halt. Outside an active excursion the flag is 0, so any
 * stray user-flagged fault stays fatal (fail loud, never silently absorb).
 */
void ring3_set_active(int active);
int  ring3_is_active(void);

/*
 * Called by the #PF handler for a CPL-3 fault the VMM declined. If a ring-3
 * excursion is active: records the fault (addr/code/rip) for the self-test to
 * read back, logs a clean report, and returns 1 — the handler must then call
 * ring3_terminate_from_fault() to unwind the excursion. Returns 0 if no
 * excursion is active (the handler then reports-and-halts as before).
 */
int syscall_handle_user_fault(uint64_t fault_addr, uint64_t error_code, uint64_t rip);

/* Self-test observation of the most recent CONTROLLED user fault. */
int      syscall_user_faulted(void);     /* 1 iff a controlled user fault occurred */
uint64_t syscall_user_fault_addr(void);  /* CR2 of that fault */
uint64_t syscall_user_fault_code(void);  /* its #PF error code (PF_* bits) */

/*
 * The asm longjmp (kernel/arch/x86_64/cpu/ring3_switch.asm) that abandons a
 * faulted ring-3 excursion: it restores the kernel context ring3_enter() saved
 * in g_r3 and returns into ring3_enter()'s caller. NEVER returns to its own
 * caller — the #PF handler calls it precisely to NOT come back. Shared with the
 * sys_exit TERMINATE path (same code; syscall_entry jumps to it too).
 */
void ring3_terminate_from_fault(void);

/*
 * The trap frame syscall_entry (ring3_switch.asm) builds on the kernel stack
 * and hands to syscall_dispatch by pointer. Field order is LOAD-BEARING: it is
 * the exact reverse of the asm's 15 GPR pushes, so that after the pushes rsp
 * points precisely at `rax` (offset 0). The CPU-pushed interrupt frame (rip,
 * cs, rflags, user_rsp, ss) sits directly above the GPRs, so it tails the
 * struct. Do not reorder either half without changing ring3_switch.asm in
 * lockstep — the mapping between them is the whole contract.
 *
 *   asm push order (first->last):  r15 r14 r13 r12 r11 r10 r9 r8
 *                                  rbp rdi rsi rdx rcx rbx rax
 *   => in-memory (low->high addr):  rax rbx rcx rdx rsi rdi rbp
 *                                   r8 r9 r10 r11 r12 r13 r14 r15
 *   => then CPU frame:              rip cs rflags user_rsp ss
 */
struct syscall_frame {
    uint64_t rax, rbx, rcx, rdx, rsi, rdi, rbp;
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
    uint64_t rip, cs, rflags, user_rsp, ss; /* CPU-pushed on the int 0x80 */
};

/*
 * The syscall entry point (kernel/arch/x86_64/cpu/ring3_switch.asm). Installed
 * at SYSCALL_VECTOR with a DPL-3 gate by idt_init() so ring 3 may invoke it.
 * Builds a struct syscall_frame, calls syscall_dispatch, then either iretqs
 * back to ring 3 (RESUME) or longjmps to ring3_enter's caller (TERMINATE).
 */
void syscall_entry(void);

/*
 * The C dispatcher. Reads f->rax (number) and the argument registers, performs
 * the syscall (writing the return value back into f->rax for the RESUME path),
 * and returns SYSCALL_RESUME or SYSCALL_TERMINATE. Runs at CPL 0 on the TSS
 * RSP0 stack, with ds/es/fs/gs still holding the user data selector (safe: long
 * mode ignores data-segment bases, and the kernel uses no gs-relative access).
 */
int syscall_dispatch(struct syscall_frame *f);

/* ---- self-test observation state (set by the dispatcher, read after) --- */
/* usermode_selftest() cannot see ring 3's registers directly, so the dispatcher
 * records what it did into private static state; the self-test reads it back
 * afterwards to prove the sys_write -> sys_exit chain actually happened and the
 * write's return value round-tripped through ring 3 (exit code == bytes
 * written). Not a general kernel API — strictly the F-D acceptance hook. */
void     syscall_reset_selftest_state(void);
int      syscall_user_did_exit(void);    /* 1 iff sys_exit was serviced */
uint64_t syscall_user_exit_code(void);   /* argument ring 3 passed to sys_exit */
uint64_t syscall_last_write_len(void);    /* byte count the last sys_write returned */

/*
 * The ring-3 user program, defined in ring3_switch.asm. Position- and
 * address-independent machine code + its message string; the kernel copies
 * these bytes into a USER page and iretqs there. It does:
 *   sys_write(1, msg, len);  edi = eax;  sys_exit(edi);
 * so the exit code equals the byte count sys_write returned — an end-to-end
 * proof the RESUME path delivered the return value back to ring 3.
 */
extern const uint8_t syscall_user_prog[];
extern const uint8_t syscall_user_prog_end[];

/*
 * v0.4 F-F negative-test payloads (ring3_switch.asm). Each is position- and
 * address-independent machine code the kernel copies into a USER page and
 * iretqs to; each deliberately performs ONE access the kernel/user separation
 * must forbid, faulting on that access:
 *   up_bad_read_kernel  — reads supervisor-only kernel memory (KERNEL_VMA)
 *   up_bad_exec_nx      — executes a non-executable (NX) page (the user stack)
 *   up_bad_write_ro     — writes a read-only (W^X-sealed) user code page
 *   up_bad_write_kernel — writes supervisor-only kernel memory (KERNEL_VMA)
 * The resulting #PF is caught at CPL 0, classified, and the excursion is
 * terminated — proving a bad ring-3 program cannot harm the kernel.
 */
extern const uint8_t up_bad_read_kernel[];
extern const uint8_t up_bad_read_kernel_end[];
extern const uint8_t up_bad_exec_nx[];
extern const uint8_t up_bad_exec_nx_end[];
extern const uint8_t up_bad_write_ro[];
extern const uint8_t up_bad_write_ro_end[];
extern const uint8_t up_bad_write_kernel[];
extern const uint8_t up_bad_write_kernel_end[];

#endif /* BUDDY_SYSCALL_H */
#define SYS_SOCKET 30ULL
#define SYS_CONNECT 31ULL
#define SYS_SEND 32ULL
#define SYS_RECV 33ULL
#define SYS_DNS_RESOLVE 34ULL
#define SYS_SOCKET_CLOSE 35ULL
#define SYS_NET_STATE 36ULL
#define SYS_POWEROFF 40ULL
/* SYS_MKDIR (46): rdi=absolute path. Requires CAP_FS_WRITE (same authority as
 * SYS_FILE_WRITE). Creates one subdirectory whose parent already exists; the FAT
 * backend journals it exactly like a file create. Returns 0, or -errno
 * (BUDDY_EINVAL/EEXIST/ENOSPC/EPERM/EIO). 46 is the next free number after the
 * 44/45 non-blocking IPC pair. */
#define SYS_MKDIR 46ULL

/* Report-only CPU utilisation meter: copies {busy_ticks, total_ticks} (uint64[2])
 * to rdi. No capability required (same class as the 41/42/43 report-only calls). */
#define SYS_CPU_UTIL 47ULL

/* Report-only volume capacity: copies {total_bytes, free_bytes} (uint64[2]) of the
 * mounted FAT volume to rdi. No capability required (same report-only class as 47);
 * reads the FAT free-cluster count, mutates nothing. Returns 0 or -1. */
#define SYS_DISK_STAT 48ULL

/* SYS_UNLINK (49): rdi=absolute path. Requires CAP_FS_WRITE (same authority as
 * SYS_MKDIR / SYS_FILE_WRITE). Permanently removes a file or an EMPTY directory;
 * the FAT backend journals it (dir-entry free is the commit point). Returns 0, or
 * -errno (EINVAL/ENOENT/EPERM/EIO; ENOTEMPTY and EFBIG surface as EINVAL/EIO). */
#define SYS_UNLINK 49ULL

/* SYS_RENAME (50): rdi=old absolute path, rsi=new absolute path. Requires
 * CAP_FS_WRITE. Relinks with no data copy (moving a large file is O(1)) — this is
 * how a file/dir is moved to the Recycle Bin and back. Returns 0, or -errno
 * (EINVAL/ENOENT/EEXIST/ENOSPC/EPERM/EIO). */
#define SYS_RENAME 50ULL

/* SYS_HOST_CURSOR (51): no args. Returns 1 if the host is compositing the
 * hardware cursor (VMMDev absolute-mouse accepted), else 0. Userspace suppresses
 * its own software cursor when this is 1 so there is exactly one cursor. */
#define SYS_HOST_CURSOR 51ULL

/* SYS_DISPLAY_POLL (52): no args. Polls the VirtualBox host display size,
 * applies a changed VBoxVGA mode, and maps any newly required framebuffer pages
 * into the calling process. Requires CAP_FB. Returns 1 if resized, 0 if unchanged
 * or unavailable, and a negative error if the request or mapping failed. */
#define SYS_DISPLAY_POLL 52ULL

/* SYS_DISPLAY_SET_MODE (53): rdi=width, rsi=height (32bpp only). Applies an
 * explicit VBE Dispi mode — the same write-verify-readback path the boot
 * negotiation uses, so a mode the hardware clamps is refused, not half-applied,
 * and the previous mode is restored. On success the caller's fixed framebuffer
 * mapping is grown to the new geometry. Requires CAP_FB. Returns 1 if applied,
 * 0 if already that mode, negative if refused (policy or hardware). */
#define SYS_DISPLAY_SET_MODE 53ULL

/* SYS_DISPLAY_MODES (54): rdi = user buffer for struct display_modes
 * { u32 count; u32 current_w, current_h; u32 w[10]; u32 h[10]; } — the modes
 * the HARDWARE verified by readback at boot (not a hardcoded list), plus the
 * current mode. count == 0 honestly means no dispi interface. Requires CAP_FB. */
#define SYS_DISPLAY_MODES 54ULL
