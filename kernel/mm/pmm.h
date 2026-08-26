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

/*
 * v0.5 G-F — allocate `count` PHYSICALLY CONTIGUOUS free pages, returning
 * the physical address of the FIRST page (all `count` frames are marked
 * allocated), or NULL if no run of `count` consecutive free frames exists.
 *
 * physical_page_alloc() gives one frame with no adjacency guarantee, which
 * is fine for page tables and stacks. A bus-mastering device, however, sees
 * ONE linear physical region: the rtl8139 RX ring (kernel/drivers/rtl8139.c)
 * is programmed with a single base address and DMAs across the whole buffer,
 * so its backing store must be physically contiguous. This is the root-cause
 * primitive for that (rule 7), not a workaround.
 *
 * count==0 returns NULL. The returned block is < 4GiB (the PMM only tracks
 * memory below PMM_MAX_TRACKED_ADDR, so it satisfies a 32-bit DMA base like
 * the rtl8139's RBSTART with no extra check). Frame 0 is never free, so a
 * successful return is never NULL-valued for a real run. Pure bitmap logic,
 * host-tested in tests/kernel/test_pmm.c.
 */
void *physical_pages_alloc_contiguous(size_t count);

/*
 * Free a block previously returned by physical_pages_alloc_contiguous(count)
 * — frees exactly the `count` frames starting at `phys_addr`. Same tolerant
 * contract as physical_page_free() applied per frame (a misaligned/out-of-
 * range/never-usable/already-free frame is skipped, not a crash). count==0
 * is a no-op. Provided for symmetry and tested on the host; the boot-time DMA
 * buffers themselves live for the life of the kernel and are never freed.
 */
void physical_pages_free_contiguous(void *phys_addr, size_t count);

/* Diagnostics — reflect real runtime state, per the v0.2 spec's explicit
 * "do not hardcode fake memory values" requirement. */
uint64_t pmm_total_usable_pages(void);
uint64_t pmm_free_pages(void);

/*
 * v0.3 Stage F fix — physical<->virtual translation through Limine's
 * higher-half direct map (HHDM).
 *
 * The PMM deals purely in PHYSICAL addresses (physical_page_alloc()
 * returns one). Under Limine base revision 2, a raw physical address is
 * NOT mapped into the address space the kernel runs in — only the HHDM
 * window (physical + a fixed offset) and the kernel image are. So code
 * that needs to DEREFERENCE a freshly allocated frame — e.g. writing a
 * new thread's initial stack frame in kernel/proc/thread.c — must use the
 * frame's HHDM alias, not the bare physical address. Skipping this is
 * exactly what caused the Stage F page fault (CR2=0x6cf68); see that
 * post-mortem / the Stage F ADR.
 *
 * The kernel provides the offset once at boot from Limine's HHDM response
 * (pmm_set_hhdm_offset). It DEFAULTS TO 0, so on the host — where the unit
 * tests never call the setter — phys == virt and every existing test
 * (test_pmm.c, test_thread_pmm.c, ...) sees byte-for-byte identical
 * behavior with no test or Makefile changes. These helpers are pure
 * arithmetic and touch no hardware, so pmm.c stays as host-testable as it
 * has always been (pmm.h's file comment).
 *
 * Home note: the offset is fundamentally a virtual-memory concept, so a
 * future VMM milestone may well relocate it. It lives with the PMM in
 * v0.3 because the PMM is the layer that hands out the physical frames
 * these translate, and because keeping it here confines the fix to the
 * one memory translation unit that every relevant unit test already
 * links — no churn to tests or the build.
 */
void pmm_set_hhdm_offset(uint64_t offset);
uint64_t pmm_hhdm_offset(void);
void *pmm_phys_to_virt(uint64_t phys_addr);
uint64_t pmm_virt_to_phys(const void *virt_addr);

#endif /* BUDDY_PMM_H */
