
#include "../../../fs/vfs.h"
#include "../../../include/spinlock.h"

// Observation Layer Ring Buffer
#define OBS_RING_SIZE 256
struct obs_event {
    uint64_t timestamp;
    uint32_t type;
    uint32_t pid;
    uint64_t data1;
    uint64_t data2;
};
static struct obs_event obs_ring[OBS_RING_SIZE];
static uint32_t obs_head = 0;
static uint32_t obs_tail = 0;
/*
 * v0.8 SMP: the observation ring is written from every syscall on every CPU
 * (obs_emit, from syscall_dispatch) and drained by SYS_OBS_POLL. head/tail are
 * a lock-free-looking pair but the producer does read-modify-write on head and
 * a five-field payload store in between, so two CPUs emitting concurrently
 * would interleave into one slot and then both publish. IF=0 in the syscall
 * gate serializes this against interrupts on ONE CPU only; it says nothing
 * about the other CPUs. Leaf lock: obs_emit() takes nothing else.
 */
static spinlock_t obs_lock = SPINLOCK_INIT;

void obs_emit(uint32_t type, uint32_t pid, uint64_t data1, uint64_t data2) {
    /* v0.8: stamp with the REAL monotonic PIT tick (timer.c), not a fabricated
     * pseudo_time++ sequence counter. */
    extern uint64_t timer_get_ticks(void);
    uint64_t ts = timer_get_ticks();

    uint64_t flags = spin_lock_irqsave(&obs_lock);
    uint32_t next = (obs_head + 1) % OBS_RING_SIZE;
    if (next != obs_tail) {
        obs_ring[obs_head].timestamp = ts;
        obs_ring[obs_head].type = type;
        obs_ring[obs_head].pid = pid;
        obs_ring[obs_head].data1 = data1;
        obs_ring[obs_head].data2 = data2;
        obs_head = next;
    }
    spin_unlock_irqrestore(&obs_lock, flags);
}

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
#include "../mm/pmm.h"
#include "../mm/uaccess.h"
#include "../../../proc/process.h"
#include "../../../proc/scheduler.h"
#include "../../../proc/thread.h"
#include "../../../drivers/serial.h"
#include "../../../include/cpu_local.h"
#include "../../../security/capability.h"
#include <stdint.h>

/*
 * v0.8 SMP: the always-on machine-parsed markers below ([lifecycle] spawn /
 * reap / ipc-*-block / ipc-*-wake) are emitted from syscalls, i.e. from any CPU
 * at any time. Composed as a run of serial_write() calls each marker is FIVE
 * separate serial_lock acquisitions, so a second CPU is free to emit its own
 * line into the middle of one and the integration tests then parse a spliced
 * value. Every such marker in this file has this exact "prefix N prefix N"
 * shape, so one helper covers all of them; see serial.h for the bracket's
 * contract (only serial_line_* between begin and end, and every begin reaches
 * its end).
 */
static void log_kv2_line(const char *k1, uint64_t v1, const char *k2, uint64_t v2)
{
    uint64_t f = serial_line_begin();
    serial_line_str(k1);
    serial_line_dec64(v1);
    serial_line_str(k2);
    serial_line_dec64(v2);
    serial_line_str("\n");
    serial_line_end(f);
}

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
extern struct scheduler preempt_sched; // from kernel_main.c

/*
 * Process table, indexed by process id (p->id). A prior version indexed this by
 * a SEPARATE `next_pid` counter while returning p->id to userspace — so sys_exit
 * (which writes g_*[me->owner->id]) and sys_wait/reap (which read g_*[pid]) all
 * addressed a DIFFERENT slot than sys_spawn wrote, silently breaking wait/reap.
 * Everything now keys off the single source of truth, p->id (assigned by
 * process_init inside process_spawn). Fixed 64 entries: a process whose id
 * exceeds it still runs but is untracked (cannot be waited/reaped) — a known
 * bound stated honestly, like the PMM's 4GiB tracking ceiling, not a silent leak
 * in the tested workload (which never approaches 64 live pids).
 */
static struct process *g_processes[64];
static int g_exit_codes[64];
static int g_pid_exited[64];
static struct thread *g_waiter[64]; /* parent thread blocked in sys_wait(pid); woken by that child's sys_exit */

/*
 * v0.8 SMP: the one lock over the four arrays above. Before SMP, `int 0x80` being
 * a DPL-3 INTERRUPT gate (IF=0) was the whole synchronisation story: nothing else
 * could run on the single CPU between a sys_wait's "has the child exited?" test
 * and its halt. With N CPUs scheduling, IF=0 masks interrupts on the CALLING CPU
 * only and says nothing about a child exiting concurrently on another one — the
 * textbook lost wakeup:
 *
 *   CPU A (sys_wait)              CPU B (child SYS_EXIT)
 *   reads g_pid_exited == 0
 *                                 g_pid_exited = 1
 *                                 g_waiter is still NULL -> wakes nobody
 *   g_waiter = me; BLOCKED
 *   sti; hlt                      <- never woken again
 *
 * The lock closes it by making BOTH sides atomic: A holds proc_lock across
 * test + register-waiter + mark-BLOCKED, B holds it across publish + wake, so one
 * of the two orderings must be observed whole. spin_lock_irqsave (not plain
 * spin_lock) because the timer ISR's scheduler path can also reach a wake, and a
 * holder preempted mid-section on its own CPU would deadlock against itself.
 *
 * Lock order, never inverted: proc_lock -> scheduler->lock (SYS_EXIT calls
 * scheduler_unblock() while holding this) and proc_lock -> pmm_lock (reap frees
 * pages). Nothing in the scheduler or PMM ever reaches back for proc_lock.
 */
static spinlock_t proc_lock = SPINLOCK_INIT;

static int64_t sys_spawn(uint64_t upath)
{
    char path[128];
    if (copy_from_user((uint8_t*)path, upath, 128) != 0) { // lazy copy
        return -(int64_t)BUDDY_EFAULT;
    }
    path[127] = '\0';

    /* Snapshot the free-page count the instant BEFORE any of this process's
     * frames are allocated (including the process-struct page just below).
     * reap_process() prints the count again after freeing EVERYTHING it owns
     * (process page included); the QEMU lifecycle test asserts the two are
     * EXACTLY equal, i.e. spawn+exit+reap leaks zero physical pages (mandate: no
     * permanent resource leaks). Real runtime state, not a hardcoded value. */
    uint64_t free_before = pmm_free_pages();

    /* One physical page backs the process struct (kernel-side HHDM alias).
     * reap_process() frees it once the process has exited and been waited for. */
    struct process *p = (struct process *)pmm_phys_to_virt((uint64_t)(uintptr_t)physical_page_alloc());
    if (!p) return -(int64_t)BUDDY_EBADF; // out of memory

    if (process_spawn(p, path, &preempt_sched) != 0) {
        physical_page_free((void *)(uintptr_t)pmm_virt_to_phys(p));
        return -(int64_t)BUDDY_EBADF;
    }

    uint64_t pid = p->id; // the real id, assigned by process_init in process_spawn

    /* v0.8 capability grant: the child's authority is the POLICY for its path
     * (policy_caps_for_path), intersected with the PARENT's own caps — a process
     * can never confer authority it does not itself hold (no privilege escalation
     * via spawn). Fail closed: a spawn with no parent process context (not
     * reachable from a genuine ring-3 caller, which always has an owner) grants
     * nothing. Authority is explicit; nothing is inferred but the path. */
    struct thread *cur = get_cpu_local()->current;
    uint64_t parent_caps = (cur && cur->owner) ? cur->owner->caps : 0;
    p->caps = policy_caps_for_path(path) & parent_caps;

    obs_emit(2 /* PROCESS_CREATE */, (uint32_t)pid, 0, 0);
    if (pid < 64) {
        uint64_t flags = spin_lock_irqsave(&proc_lock);
        g_processes[pid] = p;
        spin_unlock_irqrestore(&proc_lock, flags);
    }

    log_kv2_line("[lifecycle] spawn pid=", pid, " free_before=", free_before);

    return (int64_t)pid;
}

/*
 * Reclaim every physical page a spawned process owns, once it has exited
 * (TERMINATED) and been waited for. Called from sys_wait on the WAITING (parent)
 * thread, which runs in its OWN address space on its OWN kernel stack.
 *
 * v0.8 SMP: "its own stack, not the child's" is no longer enough. On one CPU, a
 * thread that reached SYS_EXIT had already been switched away from by the time any
 * other thread could run, so its kernel stack was provably dead. With N CPUs the
 * child's LAST act is `sti; hlt` ON ITS OWN KERNEL STACK — it is still physically
 * standing on that stack, on another CPU, when the parent returns from sys_wait.
 * Freeing it there hands a live RSP's backing frame to the PMM, which then reissues
 * it to the next allocation: silent, delayed memory corruption of the worst kind.
 *
 * So the reap now BLOCKS on the real hardware fact rather than assuming it:
 * process_wait_threads_off_cpu() spins (with PAUSE) until every owned thread
 * reports on_cpu == 0, which the owning CPU sets only from scheduler_finish_switch()
 * — i.e. after that CPU's timer ISR has already moved RSP onto a different thread's
 * frame. That is process_teardown()'s documented "every owned thread is TERMINATED
 * and off-CPU" precondition, now enforced instead of hoped for. It terminates
 * because the halted thread runs with IF=1 and its own LAPIC timer fires within a
 * millisecond, and because a CPU with an empty run queue always has its private
 * idle thread to switch to (smp_start_scheduling()).
 *
 * The spin deliberately happens with proc_lock RELEASED: the table slot is claimed
 * under the lock first (so two concurrent reapers cannot both tear the same process
 * down), then the lock is dropped for the wait so unrelated spawns/exits on other
 * CPUs are not stalled behind a millisecond-scale delay.
 */
static void reap_process(uint64_t pid)
{
    if (pid >= 64) return;

    uint64_t flags = spin_lock_irqsave(&proc_lock);
    struct process *p = g_processes[pid];
    g_processes[pid] = NULL; /* claim: a second reaper of this pid finds NULL and no-ops */
    g_pid_exited[pid] = 0;
    g_exit_codes[pid] = 0;
    g_waiter[pid]     = NULL;
    spin_unlock_irqrestore(&proc_lock, flags);

    if (p) {
        extern void process_wait_threads_off_cpu(struct process *p);
        extern void process_teardown(struct process *p);

        process_wait_threads_off_cpu(p);                            /* no CPU is on any of its stacks */
        process_teardown(p);                                        /* threads + address space */
        physical_page_free((void *)(uintptr_t)pmm_virt_to_phys(p)); /* the process-struct page */

        log_kv2_line("[lifecycle] reap pid=", pid, " free_after=", pmm_free_pages());
    }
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


static int64_t sys_write(uint64_t fd, uint64_t ubuf, uint64_t len) {
    if (fd != 1) return -1;
    uint8_t kbuf[256];
    extern int copy_from_user(void *, uint64_t, uint64_t);
    uint64_t to_copy = len > 255 ? 255 : len;
    if (copy_from_user(kbuf, ubuf, to_copy) != 0) return -1;
    kbuf[to_copy] = 0;
    extern void serial_write(const char *);
    serial_write((const char *)kbuf);
    return to_copy;
}


static int64_t sys_wait(uint64_t pid, uint64_t u_status) {
    if (pid >= 64) return -1;

    struct thread *me = get_cpu_local()->current;
    int status;

    /*
     * Block until the child exits.
     *
     * v0.8 SMP: proc_lock — not the syscall gate's IF=0 — is what makes this
     * correct. Everything that must not be split by a concurrent SYS_EXIT on
     * another CPU happens inside ONE critical section: reject-bogus-pid, test
     * g_pid_exited, register ourselves in g_waiter, and mark ourselves BLOCKED.
     * SYS_EXIT takes the same lock across publish-exit + wake-waiter, so the two
     * can only interleave as whole units. See proc_lock's comment for the exact
     * lost-wakeup this closes.
     *
     * The lock is released BEFORE `sti; hlt` (a halt holding a spinlock would
     * wedge every other CPU), which leaves a genuine window in which the child
     * exits and calls scheduler_unblock() on a thread that is still physically
     * on this CPU's stack. That is handled, not ignored: scheduler_unblock() sets
     * our state to READY but enqueue_locked() refuses to queue a thread with
     * on_cpu == 1, and this CPU's next tick then re-queues us from
     * scheduler_finish_switch() precisely because our state is READY. The wakeup
     * is deferred by one tick, never lost.
     *
     * `while`, not `if`: on resume we re-take the lock and re-test the condition
     * rather than trusting the wake (standard condition-variable discipline —
     * a spurious tick-driven resume must not be mistaken for the child exiting).
     */
    for (;;) {
        uint64_t flags = spin_lock_irqsave(&proc_lock);

        /* Reject a wait on a pid that is neither a live tracked child nor an
         * already-exited one, so a bogus pid returns an error instead of blocking
         * forever. Re-tested every iteration: another CPU's reaper could have
         * cleared the slot while we were parked. */
        if (!g_processes[pid] && !g_pid_exited[pid]) {
            spin_unlock_irqrestore(&proc_lock, flags);
            return -1;
        }
        if (g_pid_exited[pid]) {
            status = g_exit_codes[pid];
            spin_unlock_irqrestore(&proc_lock, flags);
            break;
        }
        if (!me) { /* no current thread to block on (not reachable from ring 3) */
            spin_unlock_irqrestore(&proc_lock, flags);
            return 0;
        }

        g_waiter[pid] = me;
        me->state = THREAD_BLOCKED;
        spin_unlock_irqrestore(&proc_lock, flags);

        __asm__ volatile ("sti; hlt; cli");
    }

    if (u_status) {
        extern int copy_to_user(uint64_t dst, const void *src, uint64_t len);
        if (copy_to_user(u_status, &status, sizeof(int)) != 0) return -1;
    }
    reap_process(pid); /* child is TERMINATED; reap waits for it to be off-CPU */
    return pid; // Return PID to indicate it has exited
}


#include "../../../ipc/channel.h"
#define MAX_CHANNELS 16
static struct ipc_channel g_channels[MAX_CHANNELS];
static int g_channels_init = 0;
/*
 * v0.8 SMP: the channel table was lazily initialized by an unguarded
 * `if (!g_channels_init) { ... }` duplicated in BOTH sys_ipc_send and sys_ipc_recv.
 * On one CPU that was merely redundant. On N CPUs it is a real double-init: two
 * CPUs can both see the flag clear, and the second one's ipc_channel_init() resets
 * head/count/waiting_* on a channel the first has already put a message into and
 * possibly parked a thread on — losing the message AND the waiter (that thread is
 * then BLOCKED with nobody holding a pointer to it: an unrecoverable leak of a
 * runnable process). One guarded initializer, one call site each.
 */
static spinlock_t chan_init_lock = SPINLOCK_INIT;

static void channels_ensure_init(void)
{
    if (__atomic_load_n(&g_channels_init, __ATOMIC_ACQUIRE)) {
        return; /* fast path: already published by whoever won the race */
    }
    uint64_t flags = spin_lock_irqsave(&chan_init_lock);
    if (!g_channels_init) {
        extern struct scheduler preempt_sched;
        for (int i = 0; i < MAX_CHANNELS; i++) {
            ipc_channel_init(&g_channels[i], &preempt_sched);
        }
        /* Release store: every ipc_channel_init() write above is visible to any
         * CPU that observes the flag set on the fast path. */
        __atomic_store_n(&g_channels_init, 1, __ATOMIC_RELEASE);
    }
    spin_unlock_irqrestore(&chan_init_lock, flags);
}

static int64_t sys_ipc_send(uint64_t ch_id, uint64_t ubuf, uint64_t len) {
    channels_ensure_init();
    if (ch_id >= MAX_CHANNELS) return -1;
    if (len > IPC_MSG_MAX) return -1;
    uint8_t kbuf[IPC_MSG_MAX];
    extern int copy_from_user(void *dst, uint64_t src, uint64_t len);
    if (copy_from_user(kbuf, ubuf, len) != 0) return -1;

    /*
     * Block-on-full using the PREEMPTIVE-safe discipline, NOT channel.c's
     * cooperative ipc_send() (which context_switches — invalid for a ring-3
     * thread launched on the iretq path; see channel.h). Identical mechanism to
     * sys_wait(): we mark ourselves BLOCKED and halt, and the timer path resumes
     * us once the counterparty's scheduler_unblock() re-queues us. The message
     * sits in the kernel-side kbuf, so each retry re-copies from kernel memory —
     * no repeated user fault.
     *
     * v0.8 SMP: the attempt AND the parking are one atomic step inside
     * ipc_try_send_or_park() (channel.c). Before SMP this was "ipc_try_send();
     * then set ch->waiting_sender; then halt", which relied on the syscall gate's
     * IF=0 to be indivisible — true on one CPU, false the moment a receiver can
     * run on another CPU inside that gap and free a slot without seeing a waiter.
     */
    struct ipc_channel *ch = &g_channels[ch_id];
    struct thread *me = get_cpu_local()->current;
    uint64_t pid = (me && me->owner) ? me->owner->id : 0;
    int blocked = 0;
    int64_t r;
    while ((r = ipc_try_send_or_park(ch, kbuf, (uint32_t)len, me)) == IPC_ERR_WOULDBLOCK) {
        if (!me) break; /* no current thread to block (not reachable from ring 3) */
        if (!blocked) {
            /* Instrumentation, always-on (matches sys_spawn/reap_process style):
             * emitted the FIRST time this send actually parks on a full channel.
             * Its ABSENCE in a run that was supposed to exercise send-on-full is a
             * FAIL signal, not a silent skip. */
            log_kv2_line("[lifecycle] ipc-send-block pid=", pid, " ch=", ch_id);
            blocked = 1;
        }
        __asm__ volatile ("sti; hlt; cli");
    }
    if (blocked && r >= 0) {
        /* We had parked and have now been woken + resumed via the timer's iretq
         * path, re-run ipc_try_send, and succeeded — proof the block/wake round
         * trip completed with a valid resumed context. */
        log_kv2_line("[lifecycle] ipc-send-wake pid=", pid, " ch=", ch_id);
    }
    return r;
}

static int64_t sys_ipc_recv(uint64_t ch_id, uint64_t ubuf, uint64_t maxlen) {
    channels_ensure_init();
    if (ch_id >= MAX_CHANNELS) return -1;
    uint8_t kbuf[IPC_MSG_MAX];
    uint32_t cap = maxlen > IPC_MSG_MAX ? IPC_MSG_MAX : (uint32_t)maxlen;

    /* Block-on-empty, preemptive-safe — see the symmetric note in sys_ipc_send. */
    struct ipc_channel *ch = &g_channels[ch_id];
    struct thread *me = get_cpu_local()->current;
    uint64_t pid = (me && me->owner) ? me->owner->id : 0;
    int blocked = 0;
    int64_t ret;
    while ((ret = ipc_try_recv_or_park(ch, kbuf, cap, me)) == IPC_ERR_WOULDBLOCK) {
        if (!me) break;
        if (!blocked) {
            /* Emitted the FIRST time this recv actually parks on an empty channel.
             * This is the exit-criterion marker: a ring-3 process blocking on IPC.
             * Its absence in the IPC integration test == the block never fired == FAIL. */
            log_kv2_line("[lifecycle] ipc-recv-block pid=", pid, " ch=", ch_id);
            blocked = 1;
        }
        __asm__ volatile ("sti; hlt; cli");
    }
    if (blocked && ret >= 0) {
        /* Parked, then woken by the sender's ipc_try_recv-side unblock and resumed
         * via the timer iretq path with a valid context, and the retried recv
         * succeeded — the resume half of the exit criterion. */
        log_kv2_line("[lifecycle] ipc-recv-wake pid=", pid, " ch=", ch_id);
    }
    if (ret > 0) {
        extern int copy_to_user(uint64_t dst, const void *src, uint64_t len);
        if (copy_to_user(ubuf, kbuf, ret) != 0) return -1;
    }
    return ret;
}
static int64_t sys_mmap_fb(void) {
    extern void vga_console_get_framebuffer(uint64_t *phys_addr, uint64_t *width, uint64_t *height, uint64_t *pitch, uint64_t *bpp);
    uint64_t phys_addr = 0, width = 0, height = 0, pitch = 0, bpp = 0;
    vga_console_get_framebuffer(&phys_addr, &width, &height, &pitch, &bpp);
    if (phys_addr == 0) return -(int64_t)4; // ENODEV
    
    extern void serial_write(const char*);
    extern void serial_write_hex64(uint64_t);
    serial_write("\n[DEBUG] sys_mmap_fb phys_addr = ");
    serial_write_hex64(phys_addr);
    serial_write("\n");
    
    uint64_t total_size = pitch * height;
    uint64_t virt_addr = 0x0000700000000000ULL; // Fixed mapping address
    
    extern uint64_t *vmm_get_active_pml4_virt(void);
    extern int vmm_map(uint64_t *, uint64_t, uint64_t, uint64_t);
    
    uint64_t *pml4 = vmm_get_active_pml4_virt();
    uint64_t flags = 1 | 2 | 4 | (1ULL << 3) | (1ULL << 4) | (1ULL << 63); // PRESENT | WRITE | USER | PWT | PCD | NX
    
    for (uint64_t offset = 0; offset < total_size; offset += 4096) {
        vmm_map(pml4, virt_addr + offset, phys_addr + offset, flags);
    }
    
    return virt_addr;
}

static int64_t sys_get_fb_info(uint64_t u_info) {
    extern void vga_console_get_framebuffer(uint64_t *phys_addr, uint64_t *width, uint64_t *height, uint64_t *pitch, uint64_t *bpp);
    uint64_t phys = 0, width = 0, height = 0, pitch = 0, bpp = 0;
    vga_console_get_framebuffer(&phys, &width, &height, &pitch, &bpp);
    if (phys == 0) return -(int64_t)4; /* ENODEV: no framebuffer */
    /* Match the userspace ABI exactly: struct fb_info { u32 width, height, pitch, bpp } (user/gui.h).
     * Previously this copied 4*u64 (32B) into that 16B struct — a real out-of-bounds write past the
     * caller's buffer, and the fields were reinterpreted wrongly. Pack the real values into the 16B
     * layout the caller actually declares. */
    struct { uint32_t width, height, pitch, bpp; } info = {
        (uint32_t)width, (uint32_t)height, (uint32_t)pitch, (uint32_t)bpp
    };
    extern int copy_to_user(uint64_t dst, const void *src, uint64_t len);
    if (copy_to_user(u_info, &info, sizeof(info)) != 0) return -1;
    return 0;
}

static int64_t sys_read_event_syscall(uint64_t u_ev) {
    struct gui_event {
        uint32_t type;
        uint32_t data1;
        uint32_t data2;
        uint32_t data3;
    } ev;
    extern int sys_read_event(struct gui_event *ev);
    if (!sys_read_event(&ev)) return 0; // 0 = no event
    extern int copy_to_user(uint64_t dst, const void *src, uint64_t len);
    if (copy_to_user(u_ev, (const uint8_t *)&ev, sizeof(ev)) != 0) return -1;
    return 1; // 1 = event returned
}

#define MAX_SHM_REGIONS 64
struct shm_region {
    uint64_t phys_base;
    uint64_t size;
    int used;
};
static struct shm_region shm_regions[MAX_SHM_REGIONS];
/*
 * v0.8 SMP: the region table. The find-free-slot scan below is a classic
 * test-then-claim: two CPUs in sys_shm_create() concurrently both see slot i with
 * used == 0 and both write it, so two processes are handed the same shm id while one
 * of the two contiguous physical allocations is leaked outright and the other is
 * shared by two callers that believe they own it privately. Leaf lock: nothing else
 * is taken inside the section (the PMM allocation is deliberately done OUTSIDE it).
 */
static spinlock_t shm_lock = SPINLOCK_INIT;

static int64_t sys_shm_create(uint64_t size) {
    if (size == 0 || size > 16*1024*1024) return -1;
    uint64_t pages = (size + 4095) / 4096;
    extern void *physical_pages_alloc_contiguous(uint64_t count);
    void *phys = physical_pages_alloc_contiguous(pages);
    if (!phys) return -1;

    uint64_t flags = spin_lock_irqsave(&shm_lock);
    for (int i=0; i<MAX_SHM_REGIONS; i++) {
        if (!shm_regions[i].used) {
            shm_regions[i].phys_base = (uint64_t)(uintptr_t)phys;
            shm_regions[i].size = pages * 4096;
            shm_regions[i].used = 1;
            spin_unlock_irqrestore(&shm_lock, flags);
            return i;
        }
    }
    spin_unlock_irqrestore(&shm_lock, flags);
    /* Table full: hand the frames back rather than leaking them (the pre-v0.8 code
     * returned -1 still holding the contiguous allocation — a permanent leak on
     * every failed create, which the mandate forbids). */
    physical_pages_free_contiguous(phys, pages);
    return -1;
}

static int64_t sys_shm_map(uint64_t id, uint64_t vaddr) {
    if (id >= MAX_SHM_REGIONS) return -1;
    if (vaddr & 0xFFF) return -1; // must be page aligned

    /* Snapshot the descriptor under the lock, then map outside it: the mapping loop
     * calls into the VMM (which takes its own lock) and must not re-read a table
     * entry another CPU could be mutating mid-loop. */
    uint64_t flags = spin_lock_irqsave(&shm_lock);
    int used            = shm_regions[id].used;
    uint64_t phys_base  = shm_regions[id].phys_base;
    uint64_t region_size = shm_regions[id].size;
    spin_unlock_irqrestore(&shm_lock, flags);

    if (!used) return -1;

    extern uint64_t *vmm_get_active_pml4_virt(void);
    extern int vmm_map(uint64_t *, uint64_t, uint64_t, uint64_t);
    uint64_t *pml4 = vmm_get_active_pml4_virt();
    uint64_t pte_flags = 1 | 2 | 4 | (1ULL << 63); // PRESENT | WRITE | USER | NX

    for (uint64_t offset = 0; offset < region_size; offset += 4096) {
        vmm_map(pml4, vaddr + offset, phys_base + offset, pte_flags);
    }
    return 0;
}




static int64_t sys_obs_poll(uint64_t u_ev) {
    /*
     * v0.8 SMP: the consumer side of the observation ring, under the same obs_lock
     * the producer takes. Two CPUs polling concurrently would otherwise both read
     * obs_tail, both deliver the SAME event, and advance tail twice — losing one
     * event and duplicating another. The event is copied into a kernel-stack
     * snapshot inside the section so the copy_to_user() (which can fault, and takes
     * the VMM's lock) happens with obs_lock released: obs_emit() is called from the
     * fault path's own syscalls, so holding a leaf lock across a fault is exactly
     * the kind of inversion to avoid.
     */
    struct obs_event ev;
    uint64_t flags = spin_lock_irqsave(&obs_lock);
    if (obs_tail == obs_head) {
        spin_unlock_irqrestore(&obs_lock, flags);
        return 0;
    }
    /* Field-by-field, not a struct assignment: GCC lowers a 32-byte aggregate copy
     * to a memcpy call, and this kernel links no libc (the same reason channel.c's
     * ipc_copy exists). */
    ev.timestamp = obs_ring[obs_tail].timestamp;
    ev.type      = obs_ring[obs_tail].type;
    ev.pid       = obs_ring[obs_tail].pid;
    ev.data1     = obs_ring[obs_tail].data1;
    ev.data2     = obs_ring[obs_tail].data2;
    obs_tail = (obs_tail + 1) % OBS_RING_SIZE;
    spin_unlock_irqrestore(&obs_lock, flags);

    extern int copy_to_user(uint64_t dst, const void *src, uint64_t len);
    if (copy_to_user(u_ev, &ev, sizeof(ev)) != 0) return -1;
    return 1;
}

static int64_t sys_file_open(uint64_t upath, uint32_t flags) {
    char path[128];
    extern int copy_from_user(void *, uint64_t, uint64_t);
    if (copy_from_user(path, upath, 128) != 0) return -1;
    path[127] = 0;
    int fd = -1;
    int res = vfs_open(path, flags, &fd);
    if (res < 0) return res;
    obs_emit(4 /* FILE_OPEN */, 0, (uint64_t)fd, 0);
    return fd;
}

static int64_t sys_file_read(uint64_t fd, uint64_t ubuf, uint32_t len) {
    uint8_t kbuf[512];
    uint32_t to_read = len > 512 ? 512 : len;
    uint32_t bytes_read = 0;
    int res = vfs_read(fd, kbuf, to_read, &bytes_read);
    if (res < 0) return res;
    extern int copy_to_user(uint64_t dst, const void *src, uint64_t len);
    if (copy_to_user(ubuf, kbuf, bytes_read) != 0) return -1;
    return bytes_read;
}

static int64_t sys_file_write(uint64_t fd, uint64_t ubuf, uint32_t len) {
    uint8_t kbuf[512];
    uint32_t to_write = len > 512 ? 512 : len;
    extern int copy_from_user(void *, uint64_t, uint64_t);
    if (copy_from_user(kbuf, ubuf, to_write) != 0) return -1;
    uint32_t bytes_written = 0;
    int res = vfs_write(fd, kbuf, to_write, &bytes_written);
    if (res < 0) return res;
    return bytes_written;
}

static int64_t sys_file_close(uint64_t fd) {
    return vfs_close(fd);
}

/* Per-syscall serial tracing. Off by default: at 1 it prints an entry line for
 * every single syscall (which floods the log — e.g. the compositor's poll loop
 * issues tens of thousands), plus the SYS_EXIT GS-base dump. Flip to 1 only when
 * debugging the syscall path. Error/anomaly reporting (unknown-number -ENOSYS,
 * the obs_emit trace) stays unconditional. */
#define SYSCALL_TRACE 0

int syscall_dispatch(struct syscall_frame *f)
{
    if (f->rax != 11) obs_emit(1 /* SYSCALL */, 0 /* pid */, f->rax, f->rdi);

    if (SYSCALL_TRACE) {
        serial_write("[syscall] entry: number=");
        serial_write_dec64(f->rax);
        serial_write(", from CS=");
        serial_write_hex64(f->cs);
        serial_write((f->cs & 0x3) == 0x3 ? " (CPL 3: genuine user trap)\n"
                                          : " (NOT CPL 3: unexpected)\n");
    }

    /* ---- v0.8 capability enforcement: the authorization chokepoint ----------
     * A ring-3 process may issue a syscall only if it holds the capability that
     * syscall requires. This is the single non-bypassable gate: a raw `int 0x80`
     * (see user/child.c) lands here regardless of any userspace library, so this
     * is the ONLY place enforcement is meaningful. me==NULL is the F-D/F-F
     * self-test excursion (no scheduler current) — it predates the capability
     * regime and is not a real process, so it passes through unchanged. Every
     * DENIAL is recorded in the always-on [audit] log (a security event) and the
     * syscall returns -EPERM; the caller keeps running and copes with the error.
     * ponytail: denials logged unconditionally; per-ALLOW audit is deferred to the
     * ai/permissions layer (coarse, per-tool) rather than logged here per raw
     * syscall, which the compositor would flood. */
    {
        struct thread *cur = get_cpu_local()->current;
        struct process *cp = cur ? cur->owner : (struct process *)0;
        if (cp) {
            uint64_t need = cap_required_for_syscall(f->rax);
            if (need && (cp->caps & need) != need) {
                uint64_t af = serial_line_begin();
                serial_line_str("[audit] deny pid=");
                serial_line_dec64(cp->id);
                serial_line_str(" sys=");
                serial_line_dec64(f->rax);
                serial_line_str(" need=");
                serial_line_hex64(need);
                serial_line_str(" have=");
                serial_line_hex64(cp->caps);
                serial_line_str("\n");
                serial_line_end(af);
                f->rax = (uint64_t)(-(int64_t)BUDDY_EPERM);
                return SYSCALL_RESUME;
            }
        }
    }

    switch (f->rax) {
    case SYS_WRITE:
        /* rdi=fd, rsi=buf, rdx=len (System V argument registers). Return value
         * goes back into rax for the resume path to deliver to ring 3. */
        f->rax = (uint64_t)sys_write(f->rdi, f->rsi, f->rdx);
        return SYSCALL_RESUME;
        
    case 2: // SYS_SPAWN
        f->rax = (uint64_t)sys_spawn(f->rdi);
        return SYSCALL_RESUME;
        
    case 3: // SYS_WAIT
        f->rax = (uint64_t)sys_wait(f->rdi, f->rsi);
        return SYSCALL_RESUME;
    case 4: // SYS_MMAP_FB
        f->rax = (uint64_t)sys_mmap_fb();
        return SYSCALL_RESUME;
    case 5: // SYS_GET_FB_INFO
        f->rax = (uint64_t)sys_get_fb_info(f->rdi);
        return SYSCALL_RESUME;
    case 6: // SYS_READ_EVENT
        f->rax = (uint64_t)sys_read_event_syscall(f->rdi);
        return SYSCALL_RESUME;
    case SYS_YIELD: // 16: cooperative CPU-yield hint from ring 3
        /* The desktop compositor calls this once per render iteration. The
         * timer-driven preemptive scheduler is already armed for this thread, so
         * the caller is genuinely time-sliced away on the next tick; we return
         * success immediately rather than invoking the cooperative
         * context_switch() from inside the syscall excursion, which would mix the
         * cooperative and preemptive switch mechanisms on one thread (the
         * unreconciled hazard called out in kernel_main.c). Wiring a real
         * cooperative fast-path here is deferred to the scheduler/IPC phase. */
        f->rax = 0;
        return SYSCALL_RESUME;
    case 7: // SYS_SHM_CREATE
        f->rax = (uint64_t)sys_shm_create(f->rdi);
        return SYSCALL_RESUME;
    case 8: // SYS_SHM_MAP
        f->rax = (uint64_t)sys_shm_map(f->rdi, f->rsi);
        return SYSCALL_RESUME;
    case 9: // SYS_IPC_SEND
        f->rax = (uint64_t)sys_ipc_send(f->rdi, f->rsi, f->rdx);
        return SYSCALL_RESUME;
    case 10: // SYS_IPC_RECV
        f->rax = (uint64_t)sys_ipc_recv(f->rdi, f->rsi, f->rdx);
        return SYSCALL_RESUME;





    case 11: // SYS_OBS_POLL
        f->rax = (uint64_t)sys_obs_poll(f->rdi);
        return SYSCALL_RESUME;
    case 12: // SYS_FILE_OPEN
        f->rax = (uint64_t)sys_file_open(f->rdi, f->rsi);
        return SYSCALL_RESUME;
    case 13: // SYS_FILE_READ
        f->rax = (uint64_t)sys_file_read(f->rdi, f->rsi, f->rdx);
        return SYSCALL_RESUME;
    case 14: // SYS_FILE_WRITE
        f->rax = (uint64_t)sys_file_write(f->rdi, f->rsi, f->rdx);
        return SYSCALL_RESUME;
    case 15: // SYS_FILE_CLOSE
        f->rax = (uint64_t)sys_file_close(f->rdi);
        return SYSCALL_RESUME;
    case SYS_EXIT: {

        if (SYSCALL_TRACE) {
            uint32_t a1, d1, a2, d2;
            __asm__ volatile ("rdmsr" : "=a"(a1), "=d"(d1) : "c"(0xC0000101));
            __asm__ volatile ("rdmsr" : "=a"(a2), "=d"(d2) : "c"(0xC0000102));
            serial_write("[debug] SYS_EXIT gs_base=");
            serial_write_hex64(((uint64_t)d1 << 32) | a1);
            serial_write(" kernel_gs_base=");
            serial_write_hex64(((uint64_t)d2 << 32) | a2);
            serial_write("\n");
        }

        /*
         * rdi = exit code. We run with IF=0 (int 0x80 is a DPL-3 interrupt gate),
         * so the whole sequence below — record code, mark the thread TERMINATED,
         * publish the exit, wake any waiting parent — is atomic against
         * preemption. Order matters: thread_exit() FIRST, so that if this were
         * ever moved behind a trap gate (IF=1), a preemption here still could not
         * reschedule us (decide_core re-enqueues only RUNNING threads); then
         * publish + unblock, by which point a parent that reaps us finds us
         * already TERMINATED and off the ready queue. The final `sti; hlt` is the
         * only interrupt window, and it exists precisely so the timer preempts
         * this dead thread away one last time; it never runs again.
         */
        g_user_exit_code = f->rdi;
        g_user_exited    = 1;

        struct thread *me = get_cpu_local()->current;
        int ex_pid = (me && me->owner) ? (int)me->owner->id : -1;

        extern void thread_exit(struct thread *t);
        if (me) thread_exit(me); /* -> THREAD_TERMINATED; stays linked in owner->threads for the reaper */

        if (ex_pid >= 0 && ex_pid < 64) {
            /* v0.8 SMP: publish-exit and wake-the-waiter under proc_lock, the same
             * lock sys_wait() holds across test + register + mark-BLOCKED. Without
             * it these two stores and the g_waiter read can land in the middle of a
             * parent's decision on another CPU and the wake is lost forever (see
             * proc_lock). scheduler_unblock() is called from INSIDE the section:
             * lock order is proc_lock -> scheduler->lock, never the reverse. */
            uint64_t pflags = spin_lock_irqsave(&proc_lock);
            g_exit_codes[ex_pid] = (int)f->rdi;
            g_pid_exited[ex_pid] = 1;
            if (g_waiter[ex_pid]) {
                extern void scheduler_unblock(struct scheduler *s, struct thread *t);
                scheduler_unblock(&preempt_sched, g_waiter[ex_pid]);
                g_waiter[ex_pid] = NULL;
            }
            spin_unlock_irqrestore(&proc_lock, pflags);
        }
        obs_emit(3 /* PROCESS_EXIT */, (ex_pid >= 0) ? (uint32_t)ex_pid : 0, f->rdi, 0);

        if (SYSCALL_TRACE) {
            serial_write("[syscall] sys_exit: code=");
            serial_write_dec64(f->rdi);
            serial_write(" -> terminating process\n");
        }

        if (me != 0) {
            __asm__ volatile ("sti");
            for (;;) { __asm__ volatile ("hlt"); }
        }
        /* me == NULL: the F-D/F-F single-shot ring-3 self-test excursion (no
         * scheduler current). Unwind via the longjmp path, exactly as before. */
        return SYSCALL_TERMINATE;
    }
    default:
        /* Unknown number: -ENOSYS back to ring 3, which keeps running (it is up
         * to the program to cope). F-D's own program never hits this. */
        f->rax = (uint64_t)(-(int64_t)BUDDY_ENOSYS);
        serial_write("[syscall] unknown syscall number -> -ENOSYS\n");
        return SYSCALL_RESUME;
    }
}
