/*
 * kernel/mm/pmm.c
 *
 * Bitmap physical frame allocator. See pmm.h and ADR-0008/ADR-0009 for
 * design rationale; this file is the implementation only.
 */

#include "pmm.h"
#include "../include/limine.h"
#include "../include/spinlock.h"

/*
 * Two bitmaps, not one — this is the ADR-0009 fix.
 *
 * frame_bitmap: 1 = currently unavailable (allocated OR was never usable),
 *               0 = currently free. Same convention as before.
 * usable_bitmap: 1 = this frame was classified USABLE at pmm_init() time.
 *                PERMANENT — set once during init, never changed again,
 *                including by alloc/free. This is what free() consults
 *                to reject a frame it never had any business touching,
 *                instead of trusting frame_bitmap's single overloaded bit.
 *
 * 2 * (PMM_MAX_FRAMES / 8) = 256 KiB total .bss — doubling the original
 * 128 KiB. Trivial for a kernel; not a concern at this scale.
 */
#define PMM_BITMAP_BYTES (PMM_MAX_FRAMES / 8)
static uint8_t frame_bitmap[PMM_BITMAP_BYTES];
static uint8_t usable_bitmap[PMM_BITMAP_BYTES];

/*
 * Rolling "next free frame" hint. First-fit-from-zero was O(frames) PER alloc, so
 * backing a large demand-paged region (the ~1.3GB resident model buffer =
 * ~325k pages) degraded to O(n^2): each page fault re-scanned an ever-longer run
 * of already-allocated low frames. The hint makes the common case — a burst of
 * sequential single-page allocations — O(1) amortised: start each scan where the
 * last one succeeded, wrapping once so no free frame is ever missed, and pull the
 * hint back on free so reclaimed frames are reused. Pure accounting; the bitmaps
 * remain the source of truth, so correctness is unchanged (host-tested in
 * tests/kernel/test_pmm.c). ponytail: single hint, not a free-list — enough to
 * kill the quadratic; a real free-list only if fragmentation ever bites.
 */
static uint64_t g_alloc_hint;

static uint64_t total_usable_frames = 0;
static uint64_t free_frame_count = 0;

static spinlock_t pmm_lock = SPINLOCK_INIT;

/*
 * HHDM offset for physical<->virtual translation (see pmm.h). 0 until the
 * kernel calls pmm_set_hhdm_offset() with Limine's real value — identity
 * on the host, so the unit tests, which never call the setter, are wholly
 * unaffected.
 */
static uint64_t hhdm_offset = 0;

static inline void bitmap_set(uint8_t *map, uint64_t frame)
{
    map[frame / 8] |= (uint8_t)(1u << (frame % 8));
}

static inline void bitmap_clear(uint8_t *map, uint64_t frame)
{
    map[frame / 8] &= (uint8_t)~(1u << (frame % 8));
}

static inline int bitmap_test(const uint8_t *map, uint64_t frame)
{
    return (map[frame / 8] >> (frame % 8)) & 1;
}

void pmm_init(struct limine_memmap_response *memmap)
{
    /* Pessimistic by default on both bitmaps: nothing is free, and
     * nothing is usable, until an actual USABLE memmap entry proves it. */
    for (uint64_t i = 0; i < PMM_BITMAP_BYTES; i++) {
        frame_bitmap[i] = 0xFF;
        usable_bitmap[i] = 0x00;
    }

    total_usable_frames = 0;
    free_frame_count = 0;

    if (memmap == NULL) {
        return; /* everything stays unavailable/not-usable; alloc always fails, free always rejects */
    }

    for (uint64_t i = 0; i < memmap->entry_count; i++) {
        struct limine_memmap_entry *entry = memmap->entries[i];

        if (entry->type != LIMINE_MEMMAP_USABLE) {
            continue;
        }

        uint64_t start = entry->base;
        uint64_t end = entry->base + entry->length;

        /* ADR-0009: overflow guard. Not reachable with any real Limine
         * memmap (physical addresses never approach UINT64_MAX), but
         * cheap enough that there's no reason not to have it. */
        if (end < start) {
            continue;
        }

        if (start >= PMM_MAX_TRACKED_ADDR) {
            continue;
        }
        if (end > PMM_MAX_TRACKED_ADDR) {
            end = PMM_MAX_TRACKED_ADDR;
        }

        for (uint64_t addr = start; addr < end; addr += PMM_PAGE_SIZE) {
            uint64_t frame = addr / PMM_PAGE_SIZE;

            /* ADR-0009: guard against double-counting. Not reachable
             * with a real (non-overlapping, per protocol) Limine memmap,
             * but this makes the counters correct even if that guarantee
             * were ever violated, for the cost of one bit test. */
            if (!bitmap_test(usable_bitmap, frame)) {
                bitmap_set(usable_bitmap, frame);
                bitmap_clear(frame_bitmap, frame);
                total_usable_frames++;
                free_frame_count++;
            }
        }
    }

    /*
     * Frame 0 / NULL-sentinel protection — excludes it from
     * usable_bitmap, not just frame_bitmap. This is the ADR-0009 fix:
     * previously, physical_page_free((void*)0) could re-clear
     * frame_bitmap's bit 0 because frame_bitmap alone couldn't tell
     * "protected" apart from "currently allocated." Now, frame 0 is
     * permanently absent from usable_bitmap, so physical_page_free()
     * rejects it outright regardless of frame_bitmap's state. See
     * ADR-0009 and tests/kernel/test_pmm.c for the regression tests.
     */
    if (bitmap_test(usable_bitmap, 0)) {
        bitmap_clear(usable_bitmap, 0);
        bitmap_set(frame_bitmap, 0);
        total_usable_frames--;
        free_frame_count--;
    }
}

void *physical_page_alloc(void)
{
    uint64_t flags = spin_lock_irqsave(&pmm_lock);
    /* Scan [hint, end) then wrap to [0, hint): starts where the last alloc left
     * off, but still covers every frame exactly once, so a free frame anywhere is
     * always found (identical result set to the old from-zero scan, just faster). */
    if (g_alloc_hint >= PMM_MAX_FRAMES) {
        g_alloc_hint = 0;
    }
    for (uint64_t i = 0; i < PMM_MAX_FRAMES; i++) {
        uint64_t frame = g_alloc_hint + i;
        if (frame >= PMM_MAX_FRAMES) {
            frame -= PMM_MAX_FRAMES;
        }
        if (!bitmap_test(frame_bitmap, frame)) {
            bitmap_set(frame_bitmap, frame);
            free_frame_count--;
            g_alloc_hint = frame + 1;      /* resume past this frame next time */
            void *ret = (void *)(uintptr_t)(frame * PMM_PAGE_SIZE);
            spin_unlock_irqrestore(&pmm_lock, flags);
            return ret;
        }
    }
    spin_unlock_irqrestore(&pmm_lock, flags);
    return NULL;
}

void physical_page_free(void *phys_addr)
{
    uint64_t addr = (uint64_t)(uintptr_t)phys_addr;

    if (addr % PMM_PAGE_SIZE != 0) {
        return; /* misaligned: not a page we could have handed out */
    }

    uint64_t frame = addr / PMM_PAGE_SIZE;

    if (frame >= PMM_MAX_FRAMES) {
        return; /* outside tracked range */
    }

    /*
     * ADR-0009 fix: reject any frame that was never classified USABLE at
     * pmm_init() time, BEFORE looking at frame_bitmap at all. A reserved
     * frame and an allocated frame both read as "1" there; usable_bitmap
     * is permanent and untouched by alloc/free, so it's an independent,
     * trustworthy answer to "was this ever ours to free?"
     */
    if (!bitmap_test(usable_bitmap, frame)) {
        return; /* never USABLE memory — reserved, kernel image, frame 0, etc: reject, don't corrupt */
    }

    uint64_t flags = spin_lock_irqsave(&pmm_lock);
    
    if (!bitmap_test(frame_bitmap, frame)) {
        spin_unlock_irqrestore(&pmm_lock, flags);
        return; /* already free: double-free (or freeing a never-allocated-but-usable frame) is a no-op */
    }

    bitmap_clear(frame_bitmap, frame);
    free_frame_count++;
    /* Reclaimed frame is below the hint => let the next alloc find it again. */
    if (frame < g_alloc_hint) {
        g_alloc_hint = frame;
    }

    spin_unlock_irqrestore(&pmm_lock, flags);
}

void *physical_pages_alloc_contiguous(size_t count)
{
    if (count == 0) {
        return NULL;
    }

    uint64_t flags = spin_lock_irqsave(&pmm_lock);

    /* Scan for the first run of `count` consecutive free frames. free ==
     * bit clear in frame_bitmap. Frame 0 is permanently set (never free), so
     * a run never starts at frame 0 and the returned address is never NULL.
     * O(PMM_MAX_FRAMES) worst case — a boot-time cost paid a handful of times
     * for the NIC's DMA buffers, so a plain linear scan (rule 5) is right. */
    uint64_t run_start = 0;
    uint64_t run_len = 0;

    for (uint64_t frame = 0; frame < PMM_MAX_FRAMES; frame++) {
        if (!bitmap_test(frame_bitmap, frame)) {
            if (run_len == 0) {
                run_start = frame;
            }
            run_len++;
            if (run_len == count) {
                for (uint64_t f = run_start; f < run_start + count; f++) {
                    bitmap_set(frame_bitmap, f);
                    free_frame_count--;
                }
                void *ret = (void *)(uintptr_t)(run_start * PMM_PAGE_SIZE);
                spin_unlock_irqrestore(&pmm_lock, flags);
                return ret;
            }
        } else {
            run_len = 0;   /* a used frame breaks the run */
        }
    }
    spin_unlock_irqrestore(&pmm_lock, flags);
    return NULL;
}

void physical_pages_free_contiguous(void *phys_addr, size_t count)
{
    uint64_t base = (uint64_t)(uintptr_t)phys_addr;
    for (size_t i = 0; i < count; i++) {
        /* Reuse the single-frame free's full tolerant contract per frame. */
        physical_page_free((void *)(uintptr_t)(base + (uint64_t)i * PMM_PAGE_SIZE));
    }
}

uint64_t pmm_total_usable_pages(void)
{
    return total_usable_frames;
}

uint64_t pmm_free_pages(void)
{
    return free_frame_count;
}

void pmm_set_hhdm_offset(uint64_t offset)
{
    hhdm_offset = offset;
}

uint64_t pmm_hhdm_offset(void)
{
    return hhdm_offset;
}

void *pmm_phys_to_virt(uint64_t phys_addr)
{
    return (void *)(uintptr_t)(phys_addr + hhdm_offset);
}

uint64_t pmm_virt_to_phys(const void *virt_addr)
{
    return (uint64_t)(uintptr_t)virt_addr - hhdm_offset;
}
