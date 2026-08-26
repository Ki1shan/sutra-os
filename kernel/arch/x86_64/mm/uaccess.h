/*
 * kernel/arch/x86_64/mm/uaccess.h
 *
 * v0.4 F-F: the validated kernel<->user copy primitives.
 *
 * These are the ONLY sanctioned way for the kernel to move bytes across the
 * ring boundary. Each validates the ENTIRE user range against the page tables
 * (via vmm_range_user_accessible / vmm_range_user_writable) BEFORE touching a
 * single byte, so a ring-3-supplied pointer can never steer a kernel access
 * into kernel memory, an unmapped page, or (for a write) a read-only page.
 *
 * Return convention (deliberately errno-free, so this mm-layer file need not
 * depend on the syscall ABI): 0 on success, -1 if the user range failed
 * validation. The caller maps -1 to whatever errno fits its context (sys_write
 * returns -EFAULT). A len of 0 is a successful no-op.
 *
 * NOT host-testable: the validation walks live page tables (QEMU-proven via
 * usermode_selftest / usermode_separation_selftest). The pure decision logic it
 * rests on — user_range_pages() span math and vmm_leaf_ok() — IS host-tested in
 * tests/kernel/test_vmm.c, so the honest, testable core is covered.
 *
 * TOCTOU: validate-then-copy is atomic only under F-F's single-shot,
 * interrupts-masked excursion model (see vmm.c range_all_leaves_ok()'s note).
 */

#ifndef BUDDY_UACCESS_H
#define BUDDY_UACCESS_H

#include <stdint.h>

/* Copy len bytes FROM user memory [uaddr, uaddr+len) into kernel buffer dst.
 * Validates the source range is PRESENT|USER. Returns 0, or -1 on fault. */
int copy_from_user(void *dst, uint64_t uaddr, uint64_t len);

/* Copy len bytes from kernel buffer src TO user memory [uaddr, uaddr+len).
 * Validates the destination range is PRESENT|USER|WRITE. Returns 0, or -1. */
int copy_to_user(uint64_t uaddr, const void *src, uint64_t len);

#endif /* BUDDY_UACCESS_H */
