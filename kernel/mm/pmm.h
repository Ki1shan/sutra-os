/*
 * kernel/mm/pmm.h
 *
 * Physical frame (page) allocator. Bitmap-based, deliberately simple —
 * see ADR-0008 for why bitmap over free-list, and for the known 4GiB
 * tracking ceiling this v0.2 implementation accepts.
 *
 * Deliberately hardware/kernel-independent: this file does not touch
 * serial, framebuffer, or any port I/O. That's not just style — it's
 * what makes it possible to compile and run real unit tests against
 * this exact source on a normal host (tests/kernel/test_pmm.c), instead
 * of every claim about it being "untested, no toolchain here" like the
 * v0.1 boot path had to be.
 */

#ifndef BUDDY_PMM_H
#define BUDDY_PMM_H

#include <stddef.h>
#include <stdint.h>

struct limine_memmap_response; /* forward decl — full type from limine.h */

#define PMM_PAGE_SIZE 4096ULL

/*
 * v0.2 known limitation, not an oversight: only physical memory below
 * 4GiB is tracked/allocatable. A machine (or VM) with more RAM than
 * that will have the excess simply invisible to this allocator — safe
 * (never allocated, so never corrupted), just not usable. Revisit if a
 * later milestone's workload actually needs more than 4GiB of physical
 * memory under management; v0.2's own test VMs run with 256MB (see
 * Makefile), so this is nowhere near a real constraint yet.
 */
#define PMM_MAX_TRACKED_ADDR (4ULL * 1024 * 1024 * 1024)
#define PMM_MAX_FRAMES (PMM_MAX_TRACKED_ADDR / PMM_PAGE_SIZE)

/*
 * Parses the given Limine memory map and builds the frame bitmap.
 * Must be called exactly once, before any alloc/free call. Marks every
 * frame as unavailable by default; only frames inside LIMINE_MEMMAP_USABLE
 * regions (and below PMM_MAX_TRACKED_ADDR) are cleared to "free" — see
 * ADR-0008 for why this "pessimistic by default" direction is the only
 * safe one.
 */
void pmm_init(struct limine_memmap_response *memmap);

/*
 * Returns the physical address of one free page, and marks it allocated.
 * Returns NULL if no free page exists (deterministic exhaustion, not a
 * crash). NULL is an unambiguous failure signal: pmm_init() guarantees
 * physical address 0x0 (frame 0) is never allocatable, even if a memmap
 * entry claims it's usable, specifically so a real allocation can never
 * collide with the NULL sentinel.
 */
void *physical_page_alloc(void);

/*
 * Marks a previously allocated page free again. Ignores (does not crash
 * on) an invalid address: misaligned, out of tracked range, was never
 * classified USABLE (reserved memory, kernel image, frame 0, etc.), or
 * already free (double-free is a no-op, not corruption). See pmm.c and
 * ADR-0009 for why "was this frame ever USABLE" is tracked independently
 * from "is it currently allocated" — the earlier v0.2 revision conflated
 * the two into a single bit and that was a real, reproduced bug (freeing
 * a reserved or frame-0 address could corrupt the allocator into handing
 * out that address later). Fixed; see tests/kernel/test_pmm.c for the
 * regression tests.
 */
void physical_page_free(void *phys_addr);

/* Diagnostics — reflect real runtime state, per the v0.2 spec's explicit
 * "do not hardcode fake memory values" requirement. */
uint64_t pmm_total_usable_pages(void);
uint64_t pmm_free_pages(void);

#endif /* BUDDY_PMM_H */
