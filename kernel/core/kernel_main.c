/*
 * kernel/core/kernel_main.c
 *
 * v0.3 kernel entry: init serial + framebuffer console, print the
 * success message, initialize the physical memory manager (kernel/mm),
 * run the runtime PMM acceptance check, load real interrupt
 * infrastructure (Stage E), run the timer-driven preemptive scheduling
 * demo (Stage F). Boot/console/serial sequence unchanged from v0.1/
 * v0.2 — the v0.1 success path stays observable, so everything since
 * runs strictly after it, purely additive.
 */

#include "kernel.h"
#include "../include/limine.h"
#include "../mm/memory.h"
#include "../mm/pmm.h"
#include "../drivers/serial.h"
#include "../drivers/rtc.h"
#include "../drivers/keyboard.h"
#include "../arch/x86_64/cpu/gdt.h"
#include "../arch/x86_64/mm/vmm.h"
#include "../arch/x86_64/cpu/usermode.h"
#include "../arch/x86_64/cpu/idt.h"
#include "../arch/x86_64/cpu/pic.h"
#include "../arch/x86_64/cpu/timer.h"
#include "../arch/x86_64/cpu/timer_preempt.h"
#include "../proc/process.h"
#include "../proc/thread.h"
#include "../proc/scheduler.h"
#include "../ipc/channel.h"

/*
 * Base revision tag: requests Limine base revision 2 — see ADR-0006 for
 * the reasoning (kept from the original decision; unaffected by the
 * console change from VGA text mode to framebuffer, since the
 * framebuffer request is Limine's normal feature-request mechanism and
 * works the same regardless of base revision 2 vs 3). Left un-sectioned
 * is also fine per protocol (scanned anywhere 8-byte aligned), but it's
 * placed in .limine_requests alongside framebuffer_request purely for
 * developer discoverability — both are grep-able in one place.
 */
__attribute__((used, section(".limine_requests"), aligned(8)))
static volatile uint64_t limine_base_revision[3] = LIMINE_BASE_REVISION(2);

/*
 * Framebuffer request: the actual fix for the VirtualBox display problem.
 * Revision 0 (of the request itself, not the base revision) is all v0.1
 * needs — we only read framebuffers[0], no video-mode negotiation.
 */
__attribute__((used, section(".limine_requests")))
volatile struct limine_framebuffer_request framebuffer_request = {
    .id = LIMINE_FRAMEBUFFER_REQUEST_ID,
    .revision = 0,
    .response = NULL
};

/*
 * Memory map request: new in v0.2, feeds kernel/mm/pmm.c. See ADR-0008
 * for why base revision 2 (unchanged from v0.1) is fine to keep using
 * even now that a real memmap-consuming subsystem exists.
 */
__attribute__((used, section(".limine_requests")))
volatile struct limine_memmap_request memmap_request = {
    .id = LIMINE_MEMMAP_REQUEST,
    .revision = 0,
    .response = NULL
};

/*
 * HHDM (higher-half direct map) request — new for the v0.3 Stage F fix.
 * Supplies the offset that turns a PMM-returned physical frame into a
 * dereferenceable pointer. Without it, PMM-backed thread stacks fault:
 * raw physical addresses are unmapped under Limine base revision 2. Read
 * once in kernel_main() and handed to the PMM via pmm_set_hhdm_offset()
 * before any thread_create(). See kernel/include/limine.h and the Stage F
 * page-fault post-mortem (CR2=0x6cf68).
 */
__attribute__((used, section(".limine_requests")))
volatile struct limine_hhdm_request hhdm_request = {
    .id = LIMINE_HHDM_REQUEST,
    .revision = 0,
    .response = NULL
};

/*
 * v0.2 runtime PMM acceptance check — not forensic debugging. Proves the
 * allocator behaves correctly against the REAL Limine memmap this boot
 * actually received, complementing (not replacing) the synthetic-memmap
 * coverage in tests/kernel/test_pmm.c. Confirmed working against real
 * hardware: a QEMU run against a real 14-entry memmap reported 65,069
 * usable pages and this check passing with real, distinct, page-aligned
 * addresses — see docs/development/v0.2-implementation-status.md.
 *
 * Lives here rather than in memory.c because it's inherently a
 * kernel_main-level concern: it exercises memory_init()'s effects after
 * the fact, not part of memory_init() itself.
 *
 * Deliberately does NOT touch the returned physical addresses' contents
 * (no read/write through them) — v0.2 has no virtual-memory mapping
 * guarantees beyond what Limine's base-revision-2 identity map already
 * provides (ADR-0006), and dereferencing isn't needed to prove the
 * allocator's bookkeeping is correct. This stays a bookkeeping check,
 * not a memory-access test.
 */
static void pmm_runtime_smoke_test(void)
{
    serial_write("[pmm-smoke] starting runtime smoke test against real Limine memmap\n");

    uint64_t free_before = pmm_free_pages();

    void *p1 = physical_page_alloc();
    void *p2 = physical_page_alloc();

    if (p1 == NULL || p2 == NULL) {
        serial_write("[pmm-smoke] FAIL: allocation returned NULL with usable memory reported available\n");
        return;
    }

    if (p1 == p2) {
        serial_write("[pmm-smoke] FAIL: two allocations returned the same address\n");
        return;
    }

    if ((uint64_t)(uintptr_t)p1 % PMM_PAGE_SIZE != 0 ||
        (uint64_t)(uintptr_t)p2 % PMM_PAGE_SIZE != 0) {
        serial_write("[pmm-smoke] FAIL: an allocated address was not page-aligned\n");
        return;
    }

    uint64_t free_after_alloc = pmm_free_pages();
    if (free_after_alloc != free_before - 2) {
        serial_write("[pmm-smoke] FAIL: free_pages did not decrement by exactly 2 after 2 allocations\n");
        return;
    }

    physical_page_free(p1);
    physical_page_free(p2);

    uint64_t free_after_free = pmm_free_pages();
    if (free_after_free != free_before) {
        serial_write("[pmm-smoke] FAIL: free_pages did not return to its pre-allocation value after freeing both\n");
        return;
    }

    serial_write("[pmm-smoke] PASS: alloc distinct+aligned, free-count accounting correct, frames released cleanly\n");
    serial_write("[pmm-smoke]   allocated addr 1: ");
    serial_write_hex64((uint64_t)(uintptr_t)p1);
    serial_write("\n[pmm-smoke]   allocated addr 2: ");
    serial_write_hex64((uint64_t)(uintptr_t)p2);
    serial_write("\n");
}

/*
 * v0.5 G-A device-foundation acceptance check. Proves, with interrupts still
 * globally masked (so nothing can be misdelivered), the three foundation pieces
 * this stage adds:
 *   - the new per-line PIC unmask/mask API round-trips against the real 8259
 *     interrupt-mask register (read back via pic_get_mask()) and is restored
 *     exactly — IRQ1 is left masked, honoring "no line unmasked without a
 *     handler" (pic.h);
 *   - the CMOS RTC returns a sane wall-clock (polled, no IRQ);
 *   - the monotonic-uptime API is wired to the PIT — its value is ~0 here
 *     (pre-sti), honestly labelled; liveness is the preemption demo below.
 * Emits PASS/FAIL serial evidence. Lives here, like pmm_runtime_smoke_test(),
 * because it is a kernel_main-level acceptance check over already-initialized
 * subsystems, not part of any single driver's init.
 */
static void device_selftest(void)
{
    serial_write("[dev] ===== G-A device-foundation self-test =====\n");

    /* PIC per-line mask round-trip on IRQ1 (the line G-B's keyboard will use). */
    uint16_t mask_before   = pic_get_mask();
    pic_unmask_irq(1);
    uint16_t mask_unmasked = pic_get_mask();
    pic_mask_irq(1);
    uint16_t mask_after    = pic_get_mask();

    int pic_ok = ((mask_before   & (1u << 1)) != 0) &&  /* IRQ1 started masked    */
                 ((mask_unmasked & (1u << 1)) == 0) &&  /* unmask cleared its bit */
                 (mask_after == mask_before);           /* mask restored exactly  */

    serial_write("[dev] PIC IMR: before=");
    serial_write_hex64(mask_before);
    serial_write(" unmasked(IRQ1)=");
    serial_write_hex64(mask_unmasked);
    serial_write(" remasked=");
    serial_write_hex64(mask_after);
    serial_write(pic_ok ? "  => PASS\n" : "  => FAIL\n");

    /* CMOS RTC wall-clock (polled). */
    struct rtc_time t;
    int rtc_rc = rtc_read(&t);
    int rtc_ok = (rtc_rc == 0) &&
                 (t.month >= 1 && t.month <= 12) &&
                 (t.day   >= 1 && t.day   <= 31) &&
                 (t.hour <= 23) && (t.minute <= 59) && (t.second <= 59) &&
                 (t.year >= 2000 && t.year <= 2099);

    serial_write("[dev] RTC wall-clock = ");
    serial_write_dec64(t.year);   serial_write("-");
    serial_write_dec64(t.month);  serial_write("-");
    serial_write_dec64(t.day);    serial_write(" ");
    serial_write_dec64(t.hour);   serial_write(":");
    serial_write_dec64(t.minute); serial_write(":");
    serial_write_dec64(t.second);
    serial_write(rtc_ok ? "  => PASS\n" : "  => FAIL (out of range or read timeout)\n");

    /* Uptime API wired to the PIT tick counter (advances once IF=1). */
    serial_write("[dev] timer frequency = ");
    serial_write_dec64(timer_get_frequency());
    serial_write(" Hz; uptime now = ");
    serial_write_dec64(timer_uptime_ms());
    serial_write(" ms (pre-sti, ~0 expected)\n");

    serial_write(pic_ok && rtc_ok
        ? "[dev] G-A device-foundation self-test: PASS\n"
        : "[dev] G-A device-foundation self-test: FAIL\n");
}

/*
 * v0.3 Stage F: real timer-driven preemptive scheduling demo.
 *
 * Deliberately uses PMM-backed stacks (thread_create()), unlike this
 * project's host tests which use static host arrays — those are only
 * valid on the host; a real kernel thread needs real allocated kernel
 * memory. thread_create() maps each PMM frame through the HHDM so it's
 * actually dereferenceable — a raw physical address is NOT usable
 * directly under Limine base revision 2 (only the HHDM window and kernel
 * image are mapped). That mistaken "identity-mapped" assumption, once
 * stated right here, is what caused the Stage F page fault at
 * CR2=0x6cf68; see thread_create() and the Stage F post-mortem.
 *
 * Each thread runs a tight, NEVER-cooperatively-yielding busy loop:
 * write its own id character to serial, spin, repeat forever. This is
 * a deliberate design choice, not an oversight — since these threads
 * never call scheduler_yield() or anything cooperative, the ONLY way
 * execution ever moves between them is a real timer interrupt forcibly
 * preempting mid-loop. If the resulting serial log shows the three
 * ids strictly sequentially (e.g. "111...222...333...") that would
 * mean no real preemption occurred (each thread just spins forever
 * uninterrupted). If it shows genuine interleaving (e.g.
 * "1213213123..."), that's unambiguous, unfakeable evidence the timer
 * is really firing and really switching between otherwise-non-yielding
 * threads — exactly the runtime proof this stage needs to demonstrate.
 */

static struct process preempt_proc;
static struct scheduler preempt_sched;
static struct thread preempt_t1, preempt_t2, preempt_t3;

static void preempt_spin(void)
{
    for (volatile long i = 0; i < 2000000; i++) {
        /* deliberately empty — just burning time so the timer has a
         * real window to interrupt mid-loop, not measuring anything */
    }
}

static void preempt_body_1(void) { for (;;) { serial_write("1"); preempt_spin(); } }
static void preempt_body_2(void) { for (;;) { serial_write("2"); preempt_spin(); } }
static void preempt_body_3(void) { for (;;) { serial_write("3"); preempt_spin(); } }

static void run_preemption_demo(void)
{
    serial_write("[preempt] starting timer-driven preemption demo (3 threads, ids 1/2/3)\n");
    serial_write("[preempt] watch for INTERLEAVED digits below as proof of real preemption:\n");

    process_init(&preempt_proc, "preempt-demo");
    scheduler_init(&preempt_sched);

    if (!thread_create(&preempt_t1, &preempt_proc) ||
        !thread_create(&preempt_t2, &preempt_proc) ||
        !thread_create(&preempt_t3, &preempt_proc)) {
        serial_write("[preempt] FAIL: thread_create() could not allocate a kernel stack (PMM exhausted?) — aborting demo\n");
        return;
    }

    thread_prepare_preemptive_entry(&preempt_t1, preempt_body_1);
    thread_prepare_preemptive_entry(&preempt_t2, preempt_body_2);
    thread_prepare_preemptive_entry(&preempt_t3, preempt_body_3);

    scheduler_enqueue(&preempt_sched, &preempt_t1);
    scheduler_enqueue(&preempt_sched, &preempt_t2);
    scheduler_enqueue(&preempt_sched, &preempt_t3);

    timer_preempt_init(&preempt_sched);

    /*
     * From here on, kernel_main()'s own execution point is deliberately
     * never resumed — the first timer tick abandons it in favor of the
     * first real thread (timer_preempt_decide_core()'s documented
     * NULL-current handling). This `sti` + halt loop is the last thing
     * "kernel_main" as a distinct execution context ever does; control
     * permanently transfers to the thread pool at the first tick.
     */
    __asm__ volatile ("sti");

    for (;;) {
        __asm__ volatile ("hlt");
    }
}

/*
 * v0.5 G-B: bounded PS/2 keyboard echo phase. Runs AFTER ipc_selftest() and
 * BEFORE run_preemption_demo() — this is the one window where enabling
 * interrupts early is provably safe: timer_preempt_init() has NOT run yet, so
 * timer_preempt_decide()'s g_sched==NULL guard makes every timer tick a
 * harmless tick+EOI+resume (timer_preempt.c:57-65) with no scheduler deref. So
 * `sti` here brings up IRQ0 (benign) and IRQ1 (the keyboard) without touching
 * the preemption machinery the demo below sets up.
 *
 * The phase is strictly bounded: it ends on the first Enter, or after a ~20 s
 * backstop if no Enter arrives, then re-masks IRQ1 and clears IF before
 * returning — so the F-A…F-F + G-A regression that run_preemption_demo()
 * embodies runs afterwards exactly as before (IRQ1 masked, gate still installed
 * but idle). The acceptance test injects keystrokes via QEMU QMP `send-key`
 * after seeing the READY marker; the decoded characters must appear, in order,
 * on serial — with the CPU's own `-d int` v=21 entries as the unfakeable proof
 * that real IRQ1 delivery (not a poked buffer) drove them.
 */
static void keyboard_demo(void)
{
    serial_write("\n[kbd] ===== G-B PS/2 keyboard echo phase =====\n");

    /* IF is still 0 here (run_preemption_demo()'s sti hasn't run): install the
     * gate and unmask IRQ1 with no window for an early keyboard interrupt. */
    keyboard_init();
    serial_write("[kbd] IRQ1 handler installed and line unmasked (IF still 0)\n");
    serial_write("[kbd] READY: send keystrokes now — Enter ends the phase (or ~20s backstop)\n");

    const uint64_t start_ticks   = timer_get_ticks();
    const uint64_t timeout_ticks = 2000; /* ~20 s at 100 Hz — backstop only */
    uint64_t echoed = 0;
    int done = 0;

    __asm__ volatile ("sti"); /* IRQ0 (benign tick) + IRQ1 (keyboard) now live */

    while (!done) {
        int ch;
        while ((ch = keyboard_poll_char()) >= 0) {
            if (ch == '\n' || ch == '\r') {
                serial_write("\n[kbd] Enter received — ending echo phase\n");
                done = 1;
                break;
            }
            /* Echo the decoded character AND its numeric code: the character
             * proves the decode table, the code makes the evidence exact
             * (e.g. 'B' == 66 confirms the shift path, not just "some key"). */
            char one[2] = { (char)ch, '\0' };
            serial_write("[kbd] got '");
            serial_write(one);
            serial_write("' (code ");
            serial_write_dec64((uint64_t)(unsigned)ch);
            serial_write(")\n");
            echoed++;
        }

        if (done) {
            break;
        }
        if (timer_get_ticks() - start_ticks >= timeout_ticks) {
            serial_write("\n[kbd] timeout — ending echo phase (no Enter received)\n");
            break;
        }

        __asm__ volatile ("hlt"); /* sleep until the next IRQ (timer or key) */
    }

    /* Restore the pre-phase interrupt state so run_preemption_demo() starts from
     * exactly where it did before G-B: interrupts masked, IRQ1 masked at the PIC
     * (the gate stays installed but idle — nothing will fire it). */
    __asm__ volatile ("cli");
    pic_mask_irq(1);

    serial_write("[kbd] echoed ");
    serial_write_dec64(echoed);
    serial_write(" character(s); IRQ1 re-masked, IF cleared\n");
    serial_write("[kbd] ===== end G-B keyboard echo phase =====\n");
}

void kernel_main(void)
{
    /*
     * Serial first, deliberately (handoff doc's recommended cleanup):
     * diagnostic output must be available even if framebuffer init
     * fails outright, so we're not blind while debugging a display
     * problem.
     */
    serial_init();
    vga_console_init();

    const char *message = "BUDDY KERNEL v0.3\nBoot successful.\n";

    vga_console_write(message);
    serial_write(message);

    /*
     * v0.1 success path is fully done above, unchanged, before anything
     * v0.2-specific runs — per the v0.2 spec's own requirement that it
     * "must remain observable during development."
     */
    memory_init(memmap_request.response);

    /*
     * v0.3 Stage F fix: obtain the higher-half direct map (HHDM) offset
     * and hand it to the PMM, so PMM-backed kernel stacks can be addressed
     * through the direct map instead of via their raw (unmapped) physical
     * address. MUST run before any thread_create().
     *
     * If Limine did not honor the HHDM request (response == NULL), halt
     * loudly rather than silently defaulting to offset 0: a 0 offset would
     * put us right back to dereferencing raw physical addresses — i.e.
     * re-introduce the exact Stage F page fault this change fixes. A NULL
     * response would most likely mean the request id is wrong, so failing
     * visibly here is far better than faulting obscurely inside the first
     * thread_create() later.
     */
    if (hhdm_request.response == NULL) {
        serial_write("[hhdm] FATAL: Limine returned no HHDM response — "
                     "cannot safely map kernel stacks. Halting.\n");
        arch_halt_forever();
    }
    serial_write("[hhdm] higher-half direct map offset = ");
    serial_write_hex64(hhdm_request.response->offset);
    serial_write("\n");
    pmm_set_hhdm_offset(hhdm_request.response->offset);

    /*
     * Runtime PMM acceptance check: proves the allocator works against
     * the REAL Limine memmap this specific boot received. Strictly
     * after memory_init() (needs pmm_init() to have already run),
     * strictly before halt.
     */
    pmm_runtime_smoke_test();

    /*
     * v0.4 F-A: install the kernel-owned GDT + TSS BEFORE any interrupt
     * infrastructure. This must precede idt_init(): the IDT gates and every
     * synthetic thread frame encode the current CS/SS, and after gdt_init()
     * those become our kernel selectors (0x08/0x10) instead of the ones
     * Limine happened to leave in place (0x28). Doing it first keeps the
     * IDT, the preemption frames, and arch_read_current_cs/ss() all
     * mutually consistent. gdt_init() has no memory-manager dependency, but
     * it is placed here (rather than at the very top) so the v0.1 success
     * path and the PMM checks above stay observable exactly as before.
     */
    gdt_init();

    /*
     * v0.3 Stage E: real interrupt infrastructure. idt_init() before
     * pic_remap_and_mask() (need vector 32 to be a valid gate before
     * PIC delivery could reach it), timer_init() after the remap
     * (needs vector 32 mapped to IRQ0 first). No `sti` yet — Stage E
     * only proves the infrastructure loads without crashing; Stage F
     * (timer-driven preemption) is deliberately separate follow-up
     * work, not part of this commit. See the v0.3 status doc for why.
     */
    idt_init();
    pic_remap_and_mask();
    timer_init(100);

    /*
     * v0.5 G-A: device-foundation acceptance check. Runs here — after the PIC
     * remap and PIT program, still inside the interrupts-masked window (before
     * run_preemption_demo()'s sti) — so it can exercise the new per-line PIC
     * unmask/mask API and poll the CMOS RTC with zero risk of an unhandled IRQ
     * being delivered. Purely additive; leaves the PIC mask exactly as it found
     * it (only IRQ0 unmasked).
     */
    device_selftest();

    /*
     * v0.4 F-B: bring up the kernel-authored virtual memory manager and run
     * its runtime acceptance self-test. Placed AFTER idt_init() on purpose:
     * the self-test's phase 2 deliberately triggers a real page fault, and
     * that #PF must be caught by the vector-14 dispatcher installed by
     * idt_init() — so the IDT has to be live first. Interrupts are still
     * masked here (the demo's `sti` comes later), so the timer cannot fire
     * mid-self-test; the only interrupt that occurs is the intended #PF,
     * which is an exception and fires regardless of IF. vmm_init() adopts the
     * active CR3 address space; vmm_selftest() proves map/translate/unmap and
     * on-demand #PF recovery against it, emitting serial evidence.
     */
    vmm_init();
    vmm_selftest();

    /*
     * v0.4 F-D: the ring-3 excursion that exercises the syscall ABI. Runs after
     * vmm_selftest() because it depends on the VMM to author USER page mappings
     * (F-B), to validate a ring-3-supplied buffer (vmm_range_user_accessible),
     * and on the DPL-3 int 0x80 syscall gate installed by idt_init() above.
     * Still inside the interrupts-masked window (no `sti` yet), so the excursion
     * is deterministic: the only interrupts that fire are the program's own two
     * `int 0x80` syscalls. Enters CPL 3, runs a user program that does
     * sys_write (its message appears on serial) then sys_exit, and returns to
     * ring 0 cleanly; emits serial evidence that the write happened and its
     * return value round-tripped back through ring 3. If anything is
     * misconfigured the ring-3 code faults loudly through the unchanged
     * report_and_halt path rather than failing silently.
     */
    usermode_selftest();

    /*
     * v0.4 F-F: the kernel/user separation boundary as a real security barrier.
     * Runs immediately after usermode_selftest() and still inside the
     * interrupts-masked window, using the SAME W^X install path and live DPL-3
     * syscall gate. Where F-D proved a WELL-BEHAVED ring-3 program can call the
     * kernel and exit, F-F proves a MALICIOUS one cannot harm it: four
     * deliberately-illegal payloads (read supervisor-only kernel memory; execute
     * the NX user stack; write the read-only W^X code page; write supervisor-only
     * kernel memory) are each run in ring 3, each faults, and each is caught by
     * the vector-14 handler and contained — the faulting "process" is terminated
     * via ring3_terminate_from_fault() and the kernel keeps running. That the
     * kernel reaches the NEXT line (ipc_selftest) at all — after four ring-3
     * faults — is the headline proof: no halt, no #GP, no #DF, no triple fault. The
     * self-test additionally asserts each fault's CR2 and #PF error-code bits are
     * exactly what that illegal access must produce, so a fault of the WRONG kind
     * fails the test rather than passing by accident.
     */
    usermode_separation_selftest();

    /*
     * v0.4 F-E: blocking cross-process IPC. Runs here — after usermode_selftest()
     * and still BEFORE run_preemption_demo()'s `sti` — on purpose: it uses the
     * COOPERATIVE context_switch mechanism with interrupts masked, so it must
     * complete its whole two-thread excursion before any timer tick can occur.
     * Mixing the cooperative and preemptive switch mechanisms on the same thread
     * is explicitly deferred (see thread.h / the Stage F ADR), so F-E stays
     * strictly inside the masked window and never touches the preemptive path.
     * It boots a sender thread in one process and a receiver thread in a
     * DIFFERENT process; the receiver blocks on an empty channel, the sender
     * delivers a message and wakes it, and the received bytes are verified —
     * emitting serial evidence that a message crossed a real process boundary.
     * This is also the first time context_switch.asm actually runs in the live
     * kernel (the preemption demo below exercises only the preemptive path).
     */
    ipc_selftest();

    /*
     * v0.5 G-B: PS/2 keyboard echo phase. Placed here — after ipc_selftest()'s
     * masked-window cooperative work is fully done, and before
     * run_preemption_demo() arms the preemptive scheduler — because this is the
     * only point where enabling interrupts is safe WITHOUT the scheduler being
     * live (timer_preempt_init() has not run, so the timer tick is a harmless
     * no-op; see keyboard_demo()'s comment). It is self-bounded and restores the
     * masked state before returning, so the preemption demo below is unaffected.
     */
    keyboard_demo();

    /*
     * v0.3 Stage F: real timer-driven preemptive scheduling. This call
     * never returns (see run_preemption_demo()'s own comment) — the
     * arch_halt_forever() below is a defensive backstop only, matching
     * entry.asm's own established pattern of never falling through into
     * undefined execution, for the case where PMM exhaustion prevents
     * the demo from even starting.
     */
    run_preemption_demo();

    arch_halt_forever();
}
