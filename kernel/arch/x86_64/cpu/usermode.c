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
#include "../../../mm/pmm.h"
#include "../../../drivers/serial.h"
#include <stdint.h>
#include <stddef.h>

/*
 * Map one 4 KiB USER page at va, backed by a fresh PMM frame, as
 * PRESENT|WRITE|USER. Returns the backing physical address, or 0 on PMM
 * exhaustion / map failure. (The program page is mapped writable only so the
 * kernel can copy the program into it; W^X is not enforced yet — deferred to
 * the F-F separation-hardening pass.)
 */
static uint64_t map_user_page(uint64_t va)
{
    void *frame = physical_page_alloc();
    if (frame == NULL) {
        return 0;
    }
    uint64_t phys = (uint64_t)(uintptr_t)frame;
    if (!vmm_map(va, phys, VMM_PRESENT | VMM_WRITE | VMM_USER)) {
        physical_page_free(frame);
        return 0;
    }
    return phys;
}

/* Reverse of map_user_page: unmap and release the backing frame if present. */
static void unmap_user_page(uint64_t va)
{
    uint64_t phys = vmm_translate(va);
    if (phys != VMM_NOT_MAPPED) {
        vmm_unmap(va);
        physical_page_free((void *)(uintptr_t)(phys & VMM_ADDR_MASK));
    }
}

void usermode_selftest(void)
{
    const uint64_t user_cs = GDT_SEL_UCODE | 3; /* 0x23 */
    const uint64_t user_ss = GDT_SEL_UDATA | 3; /* 0x1b */

    serial_write("[usermode] self-test starting: ring-3 program will sys_write "
                 "then sys_exit\n");

    /* The target user VAs must be unmapped, or we would be building tables
     * into a region something else owns. Check both before touching either. */
    if (vmm_translate(RING3_STUB_VA) != VMM_NOT_MAPPED ||
        vmm_translate(RING3_STACK_VA) != VMM_NOT_MAPPED) {
        serial_write("[usermode] FAIL: a target user VA is already mapped — aborting\n");
        return;
    }

    /* --- map the user code + stack pages (USER) --------------------------- */
    if (map_user_page(RING3_STUB_VA) == 0) {
        serial_write("[usermode] FAIL: could not map user program page (PMM exhausted?)\n");
        return;
    }
    if (map_user_page(RING3_STACK_VA) == 0) {
        serial_write("[usermode] FAIL: could not map user stack page (PMM exhausted?)\n");
        unmap_user_page(RING3_STUB_VA);
        return;
    }

    /* --- copy the position-independent user program into the code page ---- */
    /* Volatile destination so -O2 cannot lower this to a memcpy call this
     * freestanding kernel does not link (same reasoning as the VMM's
     * zero_frame). The program + its message string are a few dozen bytes. */
    size_t prog_len;
    {
        const uint8_t *src = syscall_user_prog;
        prog_len = (size_t)(syscall_user_prog_end - syscall_user_prog);
        volatile uint8_t *dst = (volatile uint8_t *)(uintptr_t)RING3_STUB_VA;
        for (size_t i = 0; i < prog_len; i++) {
            dst[i] = src[i];
        }
        serial_write("[usermode] mapped USER code+stack, copied ");
        serial_write_dec64((uint64_t)prog_len);
        serial_write("-byte program to ");
        serial_write_hex64(RING3_STUB_VA);
        serial_write("\n");
    }

    /* --- the excursion: drop to ring 3, run the program ------------------- */
    /* Clear the dispatcher's observation state first so what we read back can
     * only have come from THIS excursion. */
    syscall_reset_selftest_state();
    serial_write("[usermode] iretq -> CPL 3 (IF=0, deterministic); "
                 "expect the program's message on serial next:\n");
    ring3_enter(RING3_STUB_VA, RING3_STACK_TOP, user_cs, user_ss);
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
    unmap_user_page(RING3_STUB_VA);
    unmap_user_page(RING3_STACK_VA);

    serial_write("[usermode] self-test complete: ring-3 program invoked "
                 "sys_write + sys_exit through the int 0x80 syscall gate\n");
}
