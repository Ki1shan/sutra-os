/*
 * kernel/arch/x86_64/cpu/syscall.c
 *
 * v0.4 F-D: the C half of the system-call boundary. See syscall.h for the ABI
 * and scope, and ring3_switch.asm (syscall_entry) for the privileged trap
 * frame this dispatches. This file NEVER touches privileged CPU state directly
 * — it reads a validated struct syscall_frame and decides what the kernel does
 * on the caller's behalf. The security-critical decision here is a single one:
 * a ring-3 pointer may name ONLY ring-3 memory.
 */

#include "syscall.h"
#include "../mm/vmm.h"
#include "../../../drivers/serial.h"
#include <stdint.h>

/* ---- self-test observation state --------------------------------------- */
/* Lives in .bss (zero-initialized), so no runtime memset is needed — the same
 * discipline the rest of this kernel follows. Written only by the dispatcher,
 * read only by usermode_selftest(). */
static int      g_user_exited;
static uint64_t g_user_exit_code;
static uint64_t g_last_write_len;

void syscall_reset_selftest_state(void)
{
    g_user_exited    = 0;
    g_user_exit_code = 0;
    g_last_write_len = 0;
}

int      syscall_user_did_exit(void)  { return g_user_exited; }
uint64_t syscall_user_exit_code(void) { return g_user_exit_code; }
uint64_t syscall_last_write_len(void) { return g_last_write_len; }

/*
 * sys_write(fd, ubuf, len) -> bytes written, or -errno.
 *
 * The whole point of F-D's security story is the vmm_range_user_accessible()
 * check: ubuf is a value ring 3 chose, so before the kernel dereferences a
 * single byte of it, every page it spans must be PRESENT *and* USER. A pointer
 * into the kernel image, the HHDM, or Limine's supervisor-only low identity map
 * fails that test and earns -EFAULT — a ring-3 program cannot trick the kernel
 * into reading kernel memory and echoing it out the serial port. Length is
 * bounded first so the validation loop can never be pointed at an absurd span.
 */
static int64_t sys_write(uint64_t fd, uint64_t ubuf, uint64_t len)
{
    if (fd != SYSCALL_STDOUT_FD) {
        return -(int64_t)BUDDY_EBADF;
    }
    if (len == 0) {
        return 0; /* nothing to write, nothing to validate */
    }
    if (len > SYSCALL_WRITE_MAX) {
        return -(int64_t)BUDDY_EINVAL;
    }
    if (!vmm_range_user_accessible(ubuf, len)) {
        serial_write("[syscall] sys_write REJECTED: buffer not user-accessible, VA=");
        serial_write_hex64(ubuf);
        serial_write(" len=");
        serial_write_dec64(len);
        serial_write(" -> -EFAULT\n");
        return -(int64_t)BUDDY_EFAULT;
    }

    serial_write_len((const char *)(uintptr_t)ubuf, len);

    g_last_write_len = len;
    return (int64_t)len;
}

/*
 * The dispatcher. Called by syscall_entry with a pointer to the trap frame it
 * built. Returns SYSCALL_RESUME (restore the frame + iretq back to ring 3) or
 * SYSCALL_TERMINATE (abandon ring 3, longjmp to ring3_enter's caller).
 *
 * f->cs is the CPU-pushed ring-3 CS; its low two bits being 3 is unfakeable
 * proof this trap really came from CPL 3 (user code cannot forge the value the
 * CPU itself pushed). We log it once as evidence, exactly as F-C did.
 */
int syscall_dispatch(struct syscall_frame *f)
{
    serial_write("[syscall] entry: number=");
    serial_write_dec64(f->rax);
    serial_write(", from CS=");
    serial_write_hex64(f->cs);
    serial_write((f->cs & 0x3) == 0x3 ? " (CPL 3: genuine user trap)\n"
                                      : " (NOT CPL 3: unexpected)\n");

    switch (f->rax) {
    case SYS_WRITE:
        /* rdi=fd, rsi=buf, rdx=len (System V argument registers). Return value
         * goes back into rax for the resume path to deliver to ring 3. */
        f->rax = (uint64_t)sys_write(f->rdi, f->rsi, f->rdx);
        return SYSCALL_RESUME;

    case SYS_EXIT:
        /* rdi = exit code. Record it and tell syscall_entry to unwind the whole
         * excursion — there is no "return to ring 3" from exit. */
        g_user_exit_code = f->rdi;
        g_user_exited    = 1;
        serial_write("[syscall] sys_exit: code=");
        serial_write_dec64(f->rdi);
        serial_write(" -> terminating ring-3 excursion\n");
        return SYSCALL_TERMINATE;

    default:
        /* Unknown number: -ENOSYS back to ring 3, which keeps running (it is up
         * to the program to cope). F-D's own program never hits this. */
        f->rax = (uint64_t)(-(int64_t)BUDDY_ENOSYS);
        serial_write("[syscall] unknown syscall number -> -ENOSYS\n");
        return SYSCALL_RESUME;
    }
}
