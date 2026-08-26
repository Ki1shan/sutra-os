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
#include "../mm/uaccess.h"
#include "../../../drivers/serial.h"
#include <stdint.h>

/* ---- self-test observation state --------------------------------------- */
/* Lives in .bss (zero-initialized), so no runtime memset is needed — the same
 * discipline the rest of this kernel follows. Written only by the dispatcher,
 * read only by usermode_selftest(). */
static int      g_user_exited;
static uint64_t g_user_exit_code;
static uint64_t g_last_write_len;

/* ---- v0.4 F-F: controlled ring-3 fault state --------------------------- */
/* g_ring3_active gates whether an unserviceable user #PF is terminated (safe)
 * or fatal. Set/cleared by the excursion driver (usermode.c). The g_user_fault_*
 * trio records the most recent controlled fault for the self-test to verify. */
static volatile int g_ring3_active;
static int          g_user_faulted;
static uint64_t     g_user_fault_addr;
static uint64_t     g_user_fault_code;

void syscall_reset_selftest_state(void)
{
    g_user_exited     = 0;
    g_user_exit_code  = 0;
    g_last_write_len  = 0;
    /* F-F: also clear the fault record, so a value read back can only have come
     * from THIS excursion. g_ring3_active is NOT touched here — it is owned
     * explicitly by the excursion driver's set-active/clear-active bracket. */
    g_user_faulted    = 0;
    g_user_fault_addr = 0;
    g_user_fault_code = 0;
}

int      syscall_user_did_exit(void)  { return g_user_exited; }
uint64_t syscall_user_exit_code(void) { return g_user_exit_code; }
uint64_t syscall_last_write_len(void) { return g_last_write_len; }

void ring3_set_active(int active) { g_ring3_active = active; }
int  ring3_is_active(void)        { return g_ring3_active; }

int      syscall_user_faulted(void)    { return g_user_faulted; }
uint64_t syscall_user_fault_addr(void) { return g_user_fault_addr; }
uint64_t syscall_user_fault_code(void) { return g_user_fault_code; }

/*
 * v0.4 F-F: the #PF handler's hook for a CPL-3 fault the VMM could not service.
 * Returns 1 (terminate the excursion — kernel survives) only inside an active
 * ring-3 excursion; 0 otherwise so a stray user-flagged fault stays fatal. This
 * function only RECORDS and REPORTS; the actual unwind is ring3_terminate_from_
 * fault(), which the handler calls next (it cannot return, so it can't live here).
 */
int syscall_handle_user_fault(uint64_t fault_addr, uint64_t error_code, uint64_t rip)
{
    if (!g_ring3_active) {
        return 0; /* not inside a controlled excursion — let it stay fatal */
    }

    g_user_faulted    = 1;
    g_user_fault_addr = fault_addr;
    g_user_fault_code = error_code;

    serial_write("[usermode] controlled ring-3 fault: CR2=");
    serial_write_hex64(fault_addr);
    serial_write(" err=");
    serial_write_hex64(error_code);
    serial_write(" [");
    serial_write((error_code & PF_USER)    ? "U" : "s");
    serial_write((error_code & PF_WRITE)   ? "W" : "r");
    serial_write((error_code & PF_INSTR)   ? "I" : "-");
    serial_write((error_code & PF_PRESENT) ? "P" : "-");
    serial_write("] RIP=");
    serial_write_hex64(rip);
    serial_write(" -> terminating faulting process; kernel continues\n");
    return 1;
}

/*
 * sys_write(fd, ubuf, len) -> bytes written, or -errno.
 *
 * F-F: the buffer is now copied into a kernel bounce buffer via copy_from_user()
 * BEFORE anything is emitted — the kernel never dereferences the ring-3 pointer
 * directly. copy_from_user() validates that every page of [ubuf, ubuf+len) is
 * PRESENT|USER (rejecting a pointer into the kernel image, HHDM, or Limine's
 * supervisor-only low identity map with -EFAULT), so a ring-3 program still
 * cannot trick the kernel into reading kernel memory and echoing it out the
 * serial port. Length is bounded first so the bounce buffer and the validation
 * loop can never be pointed at an absurd span. The buffer is static (F-F's
 * single-shot, interrupts-masked excursion model — not reentrant, by scope).
 */
static int64_t sys_write(uint64_t fd, uint64_t ubuf, uint64_t len)
{
    static uint8_t kbuf[SYSCALL_WRITE_MAX];

    if (fd != SYSCALL_STDOUT_FD) {
        return -(int64_t)BUDDY_EBADF;
    }
    if (len == 0) {
        return 0; /* nothing to write, nothing to validate */
    }
    if (len > SYSCALL_WRITE_MAX) {
        return -(int64_t)BUDDY_EINVAL;
    }
    if (copy_from_user(kbuf, ubuf, len) != 0) {
        serial_write("[syscall] sys_write REJECTED: buffer not user-accessible, VA=");
        serial_write_hex64(ubuf);
        serial_write(" len=");
        serial_write_dec64(len);
        serial_write(" -> -EFAULT\n");
        return -(int64_t)BUDDY_EFAULT;
    }

    /* Emit from the validated kernel copy, never from the user pointer. */
    serial_write_len((const char *)kbuf, len);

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
