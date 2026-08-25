/*
 * kernel/arch/x86_64/cpu/usermode.c
 *
 * v0.4 F-C: C driver for the first ring 3 excursion. See usermode.h for scope
 * and ring3_switch.asm for the transition mechanism this calls into. This file
 * is the orchestration + verification half; the privileged mechanism (iretq to
 * CPL 3, the DPL-3 gate, the RSP0 stack switch) lives in the asm and is proven
 * only by a real QEMU boot via ring3_selftest().
 */

#include "usermode.h"
#include "gdt.h"
#include "../mm/vmm.h"
#include "../../../mm/pmm.h"
#include "../../../drivers/serial.h"
#include <stdint.h>
#include <stddef.h>

/*
 * Map one 4 KiB USER page at va, backed by a fresh PMM frame, as
 * PRESENT|WRITE|USER. Returns the backing physical address, or 0 on PMM
 * exhaustion / map failure. (The stub page is mapped writable only so the
 * kernel can copy the stub into it; W^X is not enforced yet — deferred to the
 * F-F separation-hardening pass.)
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

void ring3_selftest(void)
{
    const uint64_t user_cs = GDT_SEL_UCODE | 3; /* 0x23 */
    const uint64_t user_ss = GDT_SEL_UDATA | 3; /* 0x1b */

    serial_write("[ring3] self-test starting: entering CPL 3 and returning\n");

    /* The target user VAs must be unmapped, or we would be building tables
     * into a region something else owns. Check both before touching either. */
    if (vmm_translate(RING3_STUB_VA) != VMM_NOT_MAPPED ||
        vmm_translate(RING3_STACK_VA) != VMM_NOT_MAPPED) {
        serial_write("[ring3] FAIL: a target user VA is already mapped — aborting\n");
        return;
    }

    /* --- map the user code + stack pages (USER) --------------------------- */
    if (map_user_page(RING3_STUB_VA) == 0) {
        serial_write("[ring3] FAIL: could not map user stub page (PMM exhausted?)\n");
        return;
    }
    if (map_user_page(RING3_STACK_VA) == 0) {
        serial_write("[ring3] FAIL: could not map user stack page (PMM exhausted?)\n");
        unmap_user_page(RING3_STUB_VA);
        return;
    }

    /* --- copy the position-independent stub into the user code page ------- */
    /* Volatile destination so -O2 cannot lower this to a memcpy call this
     * freestanding kernel does not link (same reasoning as the VMM's
     * zero_frame). The stub is only a handful of bytes. */
    {
        const uint8_t *src = ring3_user_stub;
        size_t len = (size_t)(ring3_user_stub_end - ring3_user_stub);
        volatile uint8_t *dst = (volatile uint8_t *)(uintptr_t)RING3_STUB_VA;
        for (size_t i = 0; i < len; i++) {
            dst[i] = src[i];
        }
        serial_write("[ring3] mapped USER code+stack, copied ");
        serial_write_dec64((uint64_t)len);
        serial_write("-byte stub to ");
        serial_write_hex64(RING3_STUB_VA);
        serial_write("\n");
    }

    /* --- the excursion: drop to ring 3, run the stub, return via int 0x80 - */
    struct ring3_report report = { 0, 0, 0 };
    serial_write("[ring3] iretq -> CPL 3 (IF=0, deterministic); stub will int 0x80 back\n");
    ring3_enter(RING3_STUB_VA, RING3_STACK_TOP, user_cs, user_ss, &report);
    serial_write("[ring3] returned to ring 0 cleanly\n");

    /* --- verify, from the CPU-pushed frame, that we were really in ring 3 - */
    serial_write("[ring3]   ring-3 CS  = ");
    serial_write_hex64(report.ring3_cs);
    serial_write(report.ring3_cs == user_cs
                 ? " (== user CS|3: reached CPL 3)\n"
                 : " (MISMATCH: FAIL)\n");

    serial_write("[ring3]   ring-3 SS  = ");
    serial_write_hex64(report.ring3_ss);
    serial_write(report.ring3_ss == user_ss
                 ? " (== user SS|3)\n"
                 : " (MISMATCH: FAIL)\n");

    int cpl3 = ((report.ring3_cs & 0x3) == 0x3);
    serial_write("[ring3]   CPL bits of CS = ");
    serial_write_dec64(report.ring3_cs & 0x3);
    serial_write(cpl3 ? " (ring 3 confirmed)\n" : " (NOT ring 3: FAIL)\n");

    /* The stub pushed RING3_SENTINEL onto its USER stack; the CPU-captured
     * ring-3 RSP points right at it. Read it back (kernel may read a USER
     * page) only if the RSP is within the stack page we mapped. */
    int rsp_ok = (report.ring3_rsp >= RING3_STACK_VA &&
                  report.ring3_rsp <  RING3_STACK_TOP);
    serial_write("[ring3]   ring-3 RSP = ");
    serial_write_hex64(report.ring3_rsp);
    serial_write(rsp_ok ? " (within the USER stack page)\n"
                        : " (out of range: FAIL)\n");

    if (rsp_ok) {
        uint64_t sentinel = *(volatile uint64_t *)(uintptr_t)report.ring3_rsp;
        serial_write("[ring3]   value ring 3 pushed = ");
        serial_write_hex64(sentinel);
        serial_write(sentinel == RING3_SENTINEL
                     ? " (== RING3_SENTINEL: ring-3 memory write confirmed)\n"
                     : " (MISMATCH: FAIL)\n");
    }

    /* --- cleanup (intermediate page tables are left in place, like the VMM
     * self-test — a fixed few KiB for a one-shot boot self-test) ----------- */
    unmap_user_page(RING3_STUB_VA);
    unmap_user_page(RING3_STACK_VA);

    serial_write("[ring3] self-test complete: reached CPL 3 and returned to "
                 "ring 0 cleanly via the int 0x80 doorway\n");
}
