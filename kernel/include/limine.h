/*
 * kernel/include/limine.h
 *
 * MINIMAL SUBSET of the Limine boot protocol header — NOT the official
 * limine.h. This defines only the "base revision" mechanism, because
 * Buddy Kernel v0.1 makes zero other Limine feature requests (see
 * ADR-0006 for why).
 *
 * *** VERIFIED 2026-08-12 ***
 * The base revision tag values below were checked against the actual
 * official PROTOCOL.md (fetched live from Limine-Bootloader/Limine,
 * v8.x branch — the mechanism is unchanged since; confirmed working at
 * runtime against the pinned v12.5.1 binary, see
 * docs/development/v0.1-implementation-status.md for the boot log).
 * They are correct, byte for byte, against the official spec text:
 *
 *   #define LIMINE_BASE_REVISION(N) \
 *       uint64_t limine_base_revision[3] = \
 *           { 0xf9562b2d5c95a6c8, 0x6a7b384944536bdc, (N) };
 *
 * This file remains a hand-written subset (only base revision — no
 * feature request/response structs) rather than the full official
 * header. If a future milestone adds a real Limine feature request
 * (framebuffer, HHDM, memmap, etc.), fetch the actual limine.h from the
 * vendored v12.5.1 release rather than hand-extending this file — struct
 * layouts for those features have not been verified here.
 */

#ifndef BUDDY_LIMINE_H
#define BUDDY_LIMINE_H

#include <stdint.h>

/*
 * Base revision tag: three 8-byte-aligned uint64_t values placed anywhere
 * in the kernel image. The bootloader scans the image for the two magic
 * values below; the third value is the revision the kernel is requesting.
 * Source: Limine PROTOCOL.md, "Base Revision" section (stable across
 * v5.x through at least v8.x; matches multiple independent transcriptions
 * found via search on 2026-08-12).
 */
#define LIMINE_BASE_REVISION(N) \
    { 0xf9562b2d5c95a6c8ULL, 0x6a7b384944536bdcULL, (N) }

/*
 * Framebuffer request/response — added for Phase 1 repair work (VGA text
 * mode -> framebuffer console). Struct layout and macro value transcribed
 * from the excerpt of the real, already-vendored limine-12.5.1 header
 * quoted in the handoff document, plus the LIMINE_FRAMEBUFFER_REQUEST_ID
 * suffix confirmed via live search against limine-bootloader/limine v8.x
 * limine.h (unchanged mechanism through the pinned v12.5.1).
 * **LIMINE_COMMON_MAGIC's exact value below is NOT independently
 * verified** — it doesn't affect whether this sandbox's syntax check
 * compiles, only whether the numeric id[4] would be protocol-correct at
 * runtime, and the real repo doesn't use this file for that anyway (see
 * below). This sandbox copy exists ONLY so the driver code can be
 * sanity-compiled here — the real repo should keep using its actual
 * vendored official header, not this file, for anything beyond the base
 * revision tag.
 */
#define LIMINE_COMMON_MAGIC 0xc7b1dd30df4c8b88ULL, 0x0a82e883a194f07bULL
#define LIMINE_FRAMEBUFFER_REQUEST_ID \
    { LIMINE_COMMON_MAGIC, 0x9d5827dcd881dd75ULL, 0xa3148604f6fab11bULL }

#define LIMINE_PTR(TYPE) TYPE

struct limine_video_mode; /* opaque here — v0.1 never dereferences ->modes */

struct limine_framebuffer {
    LIMINE_PTR(void *) address;
    uint64_t width;
    uint64_t height;
    uint64_t pitch;
    uint16_t bpp;
    uint8_t memory_model;
    uint8_t red_mask_size;
    uint8_t red_mask_shift;
    uint8_t green_mask_size;
    uint8_t green_mask_shift;
    uint8_t blue_mask_size;
    uint8_t blue_mask_shift;
    uint8_t unused[7];
    uint64_t edid_size;
    LIMINE_PTR(void *) edid;
    uint64_t mode_count;
    LIMINE_PTR(struct limine_video_mode **) modes;
};

struct limine_framebuffer_response {
    uint64_t revision;
    uint64_t framebuffer_count;
    LIMINE_PTR(struct limine_framebuffer **) framebuffers;
};

struct limine_framebuffer_request {
    uint64_t id[4];
    uint64_t revision;
    LIMINE_PTR(struct limine_framebuffer_response *) response;
};

/*
 * Memory map request/response — added for v0.2 (physical memory manager).
 * Verified 2026-08-14 directly against limine-bootloader/limine v8.x
 * limine.h source (not just PROTOCOL.md prose this time — the actual
 * header file, fetched via search), corroborated by four independent
 * PROTOCOL.md mirrors (v4.x, v5.x, v7.x, v8.x) all agreeing on the same
 * type constants. LIMINE_MEMMAP_REQUEST's ID suffix
 * (0x67cf3d9d378a806f, 0xe304acdfc50c3c62) is directly from that source;
 * LIMINE_COMMON_MAGIC's own value carries the same caveat as above (not
 * independently verified, doesn't affect this sandbox's compile checks).
 *
 * One real correctness note, not just a transcription one: `entries` is
 * an array of POINTERS to entries, not an array of entries — access as
 * `response->entries[i]->base`, not `response->entries[i].base`. Getting
 * this wrong compiles (wrong pointer arithmetic, not a type error) but
 * reads garbage at runtime, so it's called out explicitly here rather
 * than left for whoever writes the consuming code to discover the hard
 * way.
 *
 * v8.x renamed LIMINE_MEMMAP_KERNEL_AND_MODULES to
 * LIMINE_MEMMAP_EXECUTABLE_AND_MODULES (same numeric value, 6) —
 * both names are defined below pointing at the same constant so code
 * can use either; check which name the real vendored v12.5.1 header
 * actually uses and prefer that one for consistency.
 */
#define LIMINE_MEMMAP_REQUEST \
    { LIMINE_COMMON_MAGIC, 0x67cf3d9d378a806fULL, 0xe304acdfc50c3c62ULL }

#define LIMINE_MEMMAP_USABLE                    0
#define LIMINE_MEMMAP_RESERVED                  1
#define LIMINE_MEMMAP_ACPI_RECLAIMABLE          2
#define LIMINE_MEMMAP_ACPI_NVS                  3
#define LIMINE_MEMMAP_BAD_MEMORY                4
#define LIMINE_MEMMAP_BOOTLOADER_RECLAIMABLE    5
#define LIMINE_MEMMAP_KERNEL_AND_MODULES        6
#define LIMINE_MEMMAP_EXECUTABLE_AND_MODULES    6
#define LIMINE_MEMMAP_FRAMEBUFFER               7

struct limine_memmap_entry {
    uint64_t base;
    uint64_t length;
    uint64_t type;
};

struct limine_memmap_response {
    uint64_t revision;
    uint64_t entry_count;
    LIMINE_PTR(struct limine_memmap_entry **) entries;
};

struct limine_memmap_request {
    uint64_t id[4];
    uint64_t revision;
    LIMINE_PTR(struct limine_memmap_response *) response;
};

/*
 * HHDM (higher-half direct map) request — added for the v0.3 Stage F fix.
 *
 * Why it's needed: physical_page_alloc() (kernel/mm/pmm.c) returns a raw
 * PHYSICAL address, but under Limine base revision 2 that address is NOT
 * mapped into the address space the kernel actually runs in — only the
 * HHDM window (every byte of physical RAM, aliased at physical + a fixed
 * offset) and the kernel image are. Code that DEREFERENCES a freshly
 * allocated frame (writing a new thread's initial stack frame) therefore
 * has to go through the frame's HHDM alias. Not doing so is precisely
 * what produced the Stage F page fault — a supervisor write (error_code
 * 0x2) to the unmapped physical address CR2=0x6cf68. The kernel reads
 * `response->offset` and hands it to pmm_set_hhdm_offset().
 *
 * ID suffix (0x48dcf1cb8ad2b852, 0x63984e959a98244b): the standard Limine
 * HHDM feature request id. Same status caveat as the framebuffer/memmap
 * ids above — the numeric value doesn't affect whether this sandbox
 * compiles, only whether it's protocol-correct at runtime. Here it is
 * VERIFIED AT RUNTIME, and strongly, by this kernel itself:
 * kernel_main() halts loudly if the response comes back NULL (a wrong id
 * yields a NULL response), and otherwise prints the returned offset,
 * which must equal 0xffff800000000000 — the value independently derived
 * from THIS SAME boot's framebuffer HHDM alias and kernel_main's own
 * (higher-half) stack pointer. LIMINE_COMMON_MAGIC is itself already
 * runtime-proven correct in this kernel: the framebuffer and memmap
 * responses, which use it, are honored on every boot.
 */
#define LIMINE_HHDM_REQUEST \
    { LIMINE_COMMON_MAGIC, 0x48dcf1cb8ad2b852ULL, 0x63984e959a98244bULL }

struct limine_hhdm_response {
    uint64_t revision;
    uint64_t offset;
};

struct limine_hhdm_request {
    uint64_t id[4];
    uint64_t revision;
    LIMINE_PTR(struct limine_hhdm_response *) response;
};

#define LIMINE_RSDP_REQUEST { LIMINE_COMMON_MAGIC, 0xc5e77b6b397e7b43, 0x27637845accdcf3c }

struct limine_rsdp_response {
    uint64_t revision;
    LIMINE_PTR(void *) address;
};

struct limine_rsdp_request {
    uint64_t id[4];
    uint64_t revision;
    LIMINE_PTR(struct limine_rsdp_response *) response;
};

#endif /* BUDDY_LIMINE_H */
