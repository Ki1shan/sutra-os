/*
 * kernel/arch/x86_64/cpu/usermode.c
 *
 * v0.4 F-D: C driver for the ring-3 excursion that exercises the syscall ABI.
 * See usermode.h for scope, syscall.h for the ABI, and ring3_switch.asm for the
 * transition + trap mechanism this calls into. This file is the orchestration +
 * verification half; the privileged mechanism (iretq to CPL 3, the DPL-3 gate,
 * the RSP0 stack switch, the syscall trap frame) lives in the asm and is proven
 * only by a real QEMU boot via usermode_selftest().
 */

#include "usermode.h"
#include "syscall.h"
#include "gdt.h"
#include "../mm/vmm.h"
#include "../mm/uaccess.h"
#include "../../../mm/pmm.h"
#include "../../../drivers/serial.h"
#include <stdint.h>
#include <stddef.h>

/*
 * Map one 4 KiB USER page at va, backed by a fresh PMM frame, with the given
 * leaf flags (the caller passes the full permission set, e.g.
 * PRESENT|WRITE|USER for a page it will populate, or ...|NX for a stack). USER
 * is the caller's responsibility to include. Returns the backing physical
 * address, or 0 on PMM exhaustion / map failure.
 */
static uint64_t map_user_page(uint64_t va, uint64_t flags)
{
    void *frame = physical_page_alloc();
    if (frame == NULL) {
        serial_write("PHYS ALLOC FAILED\n");
        return 0;
    }
    uint64_t phys = (uint64_t)(uintptr_t)frame;
    if (!vmm_map(vmm_get_active_pml4_virt(), va, phys, flags)) {
        serial_write("VMM MAP FAILED\n");
        physical_page_free(frame);
        return 0;
    }
    return phys;
}

/* Reverse of map_user_page: unmap and release the backing frame if present. */
static void unmap_user_page(uint64_t va)
{
    uint64_t phys = vmm_translate(vmm_get_active_pml4_virt(), va);
    if (phys != VMM_NOT_MAPPED) {
        vmm_unmap(vmm_get_active_pml4_virt(), va);
        physical_page_free((void *)(uintptr_t)(phys & VMM_ADDR_MASK));
    }
}

/*
 * v0.4 F-F: install a ring-3 program under W^X, on fresh pages at the fixed
 * user VAs. Steps:
 *   1. assert both user VAs are currently unmapped (don't clobber a live map);
 *   2. map the CODE page PRESENT|WRITE|USER — writable ONLY so we can load it;
 *   3. map the STACK page PRESENT|WRITE|USER|NX — writable data, never executable;
 *   4. load the program via copy_to_user() — this exercises the validated
 *      user-copy path against the live page tables every boot (the code page is
 *      still user-writable at this point, so the copy is legitimate);
 *   5. re-protect the CODE page to PRESENT|USER — read-only + executable. From
 *      here the page is executable but NOT writable: a user write to it faults.
 * The result is a real W^X layout: W^X for code (X, !W) and NX for the stack
 * (W, !X). Returns 1 on success, 0 (fully cleaned up) on any failure.
 */
static int install_user_program(const uint8_t *prog, size_t len)
{
    if (vmm_translate(vmm_get_active_pml4_virt(), RING3_STUB_VA) != VMM_NOT_MAPPED ||
        vmm_translate(vmm_get_active_pml4_virt(), RING3_STACK_VA) != VMM_NOT_MAPPED) {
        serial_write("[usermode] FAIL: a target user VA is already mapped — aborting\n");
        return 0;
    }

    if (map_user_page(RING3_STUB_VA, VMM_PRESENT | VMM_WRITE | VMM_USER) == 0) {
        serial_write("[usermode] FAIL: could not map user code page (PMM exhausted?)\n");
        return 0;
    }
    if (map_user_page(RING3_STACK_VA,
                      VMM_PRESENT | VMM_WRITE | VMM_USER | VMM_NX) == 0) {
        serial_write("[usermode] FAIL: could not map user stack page (PMM exhausted?)\n");
        unmap_user_page(RING3_STUB_VA);
        return 0;
    }

    /* Load through the validated copy_to_user() path (destination is USER|WRITE
     * right now). This both installs the program AND proves copy_to_user works
     * against real page tables on every boot. */
    if (copy_to_user(RING3_STUB_VA, prog, (uint64_t)len) != 0) {
        serial_write("[usermode] FAIL: copy_to_user rejected the code page\n");
        unmap_user_page(RING3_STUB_VA);
        unmap_user_page(RING3_STACK_VA);
        return 0;
    }

    /* Seal W^X: drop WRITE from the code page (keep USER; executable, since we
     * pass no NX). A subsequent user write to it now faults — proven by the
     * up_bad_write_ro separation case. */
    if (!vmm_protect(vmm_get_active_pml4_virt(), RING3_STUB_VA, VMM_PRESENT | VMM_USER)) {
        serial_write("[usermode] FAIL: vmm_protect could not seal the code page read-only\n");
        unmap_user_page(RING3_STUB_VA);
        unmap_user_page(RING3_STACK_VA);
        return 0;
    }

    return 1;
}

/* Reverse of install_user_program: release both user pages. */
static void teardown_user_program(void)
{
    unmap_user_page(RING3_STUB_VA);
    unmap_user_page(RING3_STACK_VA);
}

void usermode_selftest(void)
{
    extern uint64_t pmm_free_pages(void); extern void serial_write(const char *); extern void serial_write_dec64(uint64_t);
    serial_write("Free pages before usermode: ");
    serial_write_dec64(pmm_free_pages());
    serial_write("\n");
    const uint64_t user_cs = GDT_SEL_UCODE | 3; /* 0x23 */
    const uint64_t user_ss = GDT_SEL_UDATA | 3; /* 0x1b */

    serial_write("[usermode] self-test starting: ring-3 program will sys_write "
                 "then sys_exit (W^X enforced)\n");

    /* --- install the program under W^X (code RO+exec+USER, stack RW+NX+USER) - */
    size_t prog_len = (size_t)(syscall_user_prog_end - syscall_user_prog);
    if (!install_user_program(syscall_user_prog, prog_len)) {
        return;
    }
    serial_write("[usermode] installed ");
    serial_write_dec64((uint64_t)prog_len);
    serial_write("-byte program at ");
    serial_write_hex64(RING3_STUB_VA);
    serial_write(" (code RO+exec+USER via vmm_protect, stack RW+NX+USER)\n");

    /* --- the excursion: drop to ring 3, run the program ------------------- */
    /* Clear the dispatcher's observation state first so what we read back can
     * only have come from THIS excursion. Bracket with ring3_set_active so an
     * (unexpected) fault here would be terminated cleanly rather than halting. */
    syscall_reset_selftest_state();
    ring3_set_active(1);
    serial_write("[usermode] iretq -> CPL 3 (IF=0, deterministic); "
                 "expect the program's message on serial next:\n");
    ring3_enter(RING3_STUB_VA, RING3_STACK_TOP, user_cs, user_ss);
    ring3_set_active(0);
    serial_write("[usermode] returned to ring 0 (ring-3 program called sys_exit)\n");

    /* --- verify the sys_write -> sys_exit chain from recorded state -------- */
    int exited     = syscall_user_did_exit();
    uint64_t wrote = syscall_last_write_len();
    uint64_t code  = syscall_user_exit_code();

    serial_write("[usermode]   sys_exit reached = ");
    serial_write_dec64((uint64_t)exited);
    serial_write(exited ? " (ring-3 ran write then exit: OK)\n"
                        : " (program never exited: FAIL)\n");

    serial_write("[usermode]   sys_write byte count = ");
    serial_write_dec64(wrote);
    serial_write(wrote != 0 ? " (kernel wrote the user buffer: OK)\n"
                            : " (nothing written: FAIL)\n");

    serial_write("[usermode]   sys_exit code = ");
    serial_write_dec64(code);
    /* The program did `edi = eax` between the two syscalls, so a matching exit
     * code is unfakeable proof the write's return value round-tripped back into
     * ring 3 via the RESUME iretq — i.e. the resume path really works. */
    serial_write(code == wrote
                 ? " (== bytes written: write's return value round-tripped "
                   "through ring 3)\n"
                 : " (!= bytes written: FAIL — resume path did not deliver the "
                   "return value)\n");

    /* --- cleanup (intermediate page tables are left in place, like the VMM
     * self-test — a fixed few KiB for a one-shot boot self-test) ----------- */
    teardown_user_program();

    serial_write("[usermode] self-test complete: ring-3 program invoked "
                 "sys_write + sys_exit through the int 0x80 syscall gate, "
                 "running from a W^X (RO+exec) code page with an NX stack\n");
}

/*
 * v0.4 F-F: run ONE deliberately-illegal ring-3 payload and assert the fault it
 * provokes is caught, correctly classified, and contained. The payload is
 * installed exactly like the legit program (W^X: RO+exec code page, NX stack),
 * then entered at CPL 3. It performs a single forbidden access and faults; the
 * vector-14 handler (idt.c) hands the fault to syscall_handle_user_fault()
 * (which records it and returns 1, because the excursion is active) and then
 * calls ring3_terminate_from_fault() — the SAME longjmp sys_exit uses — so
 * ring3_enter() returns here normally with the faulting "process" abandoned.
 *
 * Checks, all from state the fault path recorded (the payload cannot fake any of
 * it — the CPU pushed the error code and CR2):
 *   - a controlled fault was actually taken (faulted == 1);
 *   - CR2 is EXACTLY the address the payload was built to poke (expect_cr2);
 *   - every bit in require_bits is set in the #PF error code, and none in
 *     forbid_bits is — i.e. the fault is the RIGHT KIND (read vs write vs fetch,
 *     present-protection vs not-present, user-mode);
 *   - sys_exit was NOT reached (did_exit == 0): the process died by fault, not
 *     by a clean voluntary exit.
 * Returns 1 iff every check passes.
 */
static int run_separation_case(const char *name,
                               const uint8_t *prog, const uint8_t *prog_end,
                               uint64_t expect_cr2,
                               uint64_t require_bits, uint64_t forbid_bits)
{
    const uint64_t user_cs = GDT_SEL_UCODE | 3; /* 0x23 */
    const uint64_t user_ss = GDT_SEL_UDATA | 3; /* 0x1b */

    serial_write("\n[usermode] --- separation case ");
    serial_write(name);
    serial_write(" ---\n");

    size_t len = (size_t)(prog_end - prog);
    if (!install_user_program(prog, len)) {
        serial_write("[usermode]   FAIL: could not install payload\n");
        return 0;
    }

    /* The controlled excursion. ring3_set_active(1) is what makes an
     * unserviceable ring-3 #PF terminate-not-halt; without it the same fault
     * would (correctly) be fatal. */
    syscall_reset_selftest_state();
    ring3_set_active(1);
    ring3_enter(RING3_STUB_VA, RING3_STACK_TOP, user_cs, user_ss);
    ring3_set_active(0);

    int      faulted  = syscall_user_faulted();
    uint64_t addr     = syscall_user_fault_addr();
    uint64_t code     = syscall_user_fault_code();
    int      did_exit = syscall_user_did_exit();
    int      ok       = 1;

    serial_write("[usermode]   controlled fault taken = ");
    serial_write_dec64((uint64_t)faulted);
    if (!faulted) { ok = 0; serial_write(" (FAIL: no fault recorded)\n"); }
    else          {         serial_write(" (OK)\n"); }

    serial_write("[usermode]   CR2 = ");
    serial_write_hex64(addr);
    serial_write(" (expected ");
    serial_write_hex64(expect_cr2);
    if (addr != expect_cr2) { ok = 0; serial_write(": FAIL)\n"); }
    else                    {         serial_write(": OK)\n"); }

    serial_write("[usermode]   err = ");
    serial_write_hex64(code);
    serial_write(" [");
    serial_write((code & PF_USER)    ? "U" : "s");
    serial_write((code & PF_WRITE)   ? "W" : "r");
    serial_write((code & PF_INSTR)   ? "I" : "-");
    serial_write((code & PF_PRESENT) ? "P" : "-");
    serial_write("]\n");

    serial_write("[usermode]   required #PF bits present = ");
    if ((code & require_bits) != require_bits) { ok = 0; serial_write("no (FAIL)\n"); }
    else                                       {         serial_write("yes (OK)\n"); }

    serial_write("[usermode]   forbidden #PF bits absent = ");
    if ((code & forbid_bits) != 0) { ok = 0; serial_write("no (FAIL)\n"); }
    else                           {         serial_write("yes (OK)\n"); }

    serial_write("[usermode]   sys_exit NOT reached = ");
    if (did_exit) { ok = 0; serial_write("no (FAIL: payload exited cleanly?!)\n"); }
    else          {         serial_write("yes (OK: killed by fault, not exit)\n"); }

    teardown_user_program();

    serial_write("[usermode]   => ");
    serial_write(ok ? "PASS" : "FAIL");
    serial_write("\n");
    return ok;
}

void usermode_separation_selftest(void)
{
    serial_write("\n[usermode] ===== F-F kernel/user separation self-test =====\n");
    serial_write("[usermode] four deliberately-illegal ring-3 payloads run in "
                 "sequence; each MUST fault in a\n");
    serial_write("[usermode] controlled way, have its faulting process "
                 "terminated, and leave the kernel alive\n");

    int pass = 0, total = 0;

    /* (B) A ring-3 data read of supervisor-only kernel memory. The page is
     * present but has USER clear, so this is a present-protection violation, in
     * user mode, on a READ (no PF_WRITE, no PF_INSTR). */
    total++;
    pass += run_separation_case(
        "B (read supervisor-only kernel memory @ KERNEL_VMA)",
        up_bad_read_kernel, up_bad_read_kernel_end,
        0xffffffff80000000ULL,
        PF_PRESENT | PF_USER,
        PF_WRITE | PF_INSTR);

    /* (C) A ring-3 instruction fetch from the NX-mapped user stack. Present
     * page, user mode, instruction fetch (PF_INSTR) — but not a write. */
    total++;
    pass += run_separation_case(
        "C (execute the NX user stack page)",
        up_bad_exec_nx, up_bad_exec_nx_end,
        RING3_STACK_VA,
        PF_PRESENT | PF_USER | PF_INSTR,
        PF_WRITE);

    /* (D) A ring-3 write to the W^X-sealed (read-only) user code page. Present
     * page, user mode, write (PF_WRITE) — but not an instruction fetch. */
    total++;
    pass += run_separation_case(
        "D (write the read-only W^X user code page)",
        up_bad_write_ro, up_bad_write_ro_end,
        RING3_STUB_VA,
        PF_PRESENT | PF_USER | PF_WRITE,
        PF_INSTR);

    /* (E) A ring-3 WRITE to supervisor-only kernel memory — the literal
     * complement of case B (which read it). Present supervisor page, user mode,
     * write: the U/S check denies the CPL-3 access and the error code carries W.
     * B + E together prove ring 3 is denied BOTH read and write to kernel
     * memory, directly evidencing "userspace cannot write protected kernel
     * memory". */
    total++;
    pass += run_separation_case(
        "E (write supervisor-only kernel memory @ KERNEL_VMA)",
        up_bad_write_kernel, up_bad_write_kernel_end,
        0xffffffff80000000ULL,
        PF_PRESENT | PF_USER | PF_WRITE,
        PF_INSTR);

    /* Reaching this line is itself the headline F-F result: four separate
     * ring-3 faults were each caught and contained with no halt, no #GP, no #DF,
     * and no triple fault. The tally below is corroboration, not the proof. */
    serial_write("\n[usermode] separation self-test tally: ");
    serial_write_dec64((uint64_t)pass);
    serial_write(" / ");
    serial_write_dec64((uint64_t)total);
    serial_write(pass == total
                 ? " cases PASSED — kernel survived every illegal ring-3 access\n"
                 : " cases passed — SOME CASE FAILED (see above)\n");
    serial_write("[usermode] ===== end F-F separation self-test =====\n");
}
