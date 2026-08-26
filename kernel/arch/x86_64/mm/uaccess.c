/*
 * kernel/arch/x86_64/mm/uaccess.c
 *
 * v0.4 F-F: implementation of the validated kernel<->user copy primitives.
 * See uaccess.h for the contract. This file deliberately holds NO privileged
 * CPU state and NO knowledge of the syscall ABI — it is pure "validate the
 * range, then move bytes" over the VMM's range guards.
 */

#include "uaccess.h"
#include "vmm.h"
#include <stdint.h>
#include <stddef.h>

/*
 * Byte copies are written through VOLATILE pointers on purpose: at -O2, GCC's
 * loop-distribute-patterns pass would otherwise lower these into calls to
 * memcpy(), which this freestanding kernel does not link (same hazard, and same
 * fix, as vmm.c's zero_frame() and usermode.c's program copy). Volatile stores
 * are never coalesced into that library call. The ranges here are tiny
 * (syscall buffers, a few dozen bytes for the test programs), so the byte loop
 * is not a hot path.
 */

int copy_from_user(void *dst, uint64_t uaddr, uint64_t len)
{
    if (len == 0) {
        return 0; /* nothing to copy, nothing to validate */
    }
    if (!vmm_range_user_accessible(uaddr, len)) {
        return -1;
    }
    volatile const uint8_t *s = (volatile const uint8_t *)(uintptr_t)uaddr;
    volatile uint8_t       *d = (volatile uint8_t *)dst;
    for (uint64_t i = 0; i < len; i++) {
        d[i] = s[i];
    }
    return 0;
}

int copy_to_user(uint64_t uaddr, const void *src, uint64_t len)
{
    if (len == 0) {
        return 0;
    }
    if (!vmm_range_user_writable(uaddr, len)) {
        return -1;
    }
    volatile const uint8_t *s = (volatile const uint8_t *)src;
    volatile uint8_t       *d = (volatile uint8_t *)(uintptr_t)uaddr;
    for (uint64_t i = 0; i < len; i++) {
        d[i] = s[i];
    }
    return 0;
}
