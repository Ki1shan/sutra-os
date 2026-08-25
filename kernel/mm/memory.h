/*
 * kernel/mm/memory.h
 *
 * Top-level v0.2 memory subsystem entry point. Thin — its job is
 * ordering (parse memmap, init the frame allocator, log what we now
 * know) and documenting the paging decision, not implementing anything
 * pmm.c doesn't already do.
 */

#ifndef BUDDY_MEMORY_H
#define BUDDY_MEMORY_H

struct limine_memmap_response;

/*
 * Runs pmm_init() against the given memmap, logs memory-map and
 * allocator diagnostics to serial, and documents (via paging_init(),
 * called internally) the paging state this kernel continues to rely on.
 * Call once, after console+serial init, before any code that might want
 * to allocate a physical page.
 */
void memory_init(struct limine_memmap_response *memmap);

#endif /* BUDDY_MEMORY_H */
