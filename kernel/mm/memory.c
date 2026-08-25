/*
 * kernel/mm/memory.c
 *
 * See memory.h. Two things happen here: physical frame allocator setup
 * (delegates to pmm.c), and a deliberate non-decision about paging that
 * needs to be as visible in code as it is in ADR-0008.
 */

#include "memory.h"
#include "pmm.h"
#include "../drivers/serial.h"
#include "../include/limine.h"
#include <stdint.h>

/*
 * v0.2 does NOT build new page tables. Per the v0.2 spec's own §7: "If
 * v0.2 does not require replacing an existing Limine-provided paging
 * setup, do not replace it unnecessarily." It doesn't — the kernel
 * still runs entirely inside Limine's boot-time page tables (base
 * revision 2, unconditional identity+HHDM map of the first 4GiB,
 * ADR-0006), and physical_page_alloc() just hands out physical
 * addresses that happen to already be valid pointers under that
 * mapping, with no kernel-owned page table code involved at all.
 *
 * This function exists so that fact is asserted in code, not just
 * assumed silently — a future milestone that actually needs to build
 * kernel-owned page tables (almost certainly v0.4, when
 * kernel/userspace separation needs distinct address spaces) has one
 * clear place to start, with the current assumptions spelled out
 * instead of buried in an allocator that never mentions paging at all.
 */
static void paging_init(void)
{
    serial_write("[memory] paging_init: no kernel-owned page tables built (still true as of v0.3).\n");
    serial_write("[memory] still running under Limine's boot-time page tables ");
    serial_write("(base revision 2, first 4GiB identity+HHDM mapped — ADR-0006).\n");
    serial_write("[memory] physical_page_alloc() addresses are valid pointers ");
    serial_write("under that existing mapping; no kernel VMM exists yet.\n");
}

static void log_memmap_summary(struct limine_memmap_response *memmap)
{
    if (memmap == NULL) {
        serial_write("[memory] memmap response is NULL — Limine did not honor the request\n");
        return;
    }

    uint64_t usable_bytes = 0;
    uint64_t reserved_bytes = 0;
    uint64_t other_bytes = 0;

    serial_write("[memory] memmap entries: ");
    serial_write_dec64(memmap->entry_count);
    serial_write("\n");

    for (uint64_t i = 0; i < memmap->entry_count; i++) {
        struct limine_memmap_entry *entry = memmap->entries[i];
        switch (entry->type) {
            case LIMINE_MEMMAP_USABLE:
                usable_bytes += entry->length;
                break;
            case LIMINE_MEMMAP_RESERVED:
            case LIMINE_MEMMAP_ACPI_RECLAIMABLE:
            case LIMINE_MEMMAP_ACPI_NVS:
            case LIMINE_MEMMAP_BAD_MEMORY:
                reserved_bytes += entry->length;
                break;
            default:
                /* bootloader-reclaimable, kernel/modules, framebuffer,
                 * or an unrecognized future type: counted separately
                 * rather than silently folded into "usable" or
                 * "reserved" — neither label would be accurate. */
                other_bytes += entry->length;
                break;
        }
    }

    serial_write("[memory] usable bytes:  ");
    serial_write_dec64(usable_bytes);
    serial_write("\n[memory] reserved bytes: ");
    serial_write_dec64(reserved_bytes);
    serial_write("\n[memory] other bytes (kernel/modules, framebuffer, bootloader-reclaimable): ");
    serial_write_dec64(other_bytes);
    serial_write("\n");
}

void memory_init(struct limine_memmap_response *memmap)
{
    log_memmap_summary(memmap);

    pmm_init(memmap);

    serial_write("[memory] pmm_init complete. total usable pages: ");
    serial_write_dec64(pmm_total_usable_pages());
    serial_write(", free pages: ");
    serial_write_dec64(pmm_free_pages());
    serial_write("\n");

    paging_init();
}
