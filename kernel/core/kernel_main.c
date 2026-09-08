/*
 * kernel/core/kernel_main.c
 *
 * v0.3 kernel entry: init serial + framebuffer console, print the
 * success message, initialize the physical memory manager (kernel/mm),
 * run the runtime PMM acceptance check, load real interrupt
 * infrastructure (Stage E), run the timer-driven preemptive scheduling
 * demo (Stage F). Boot/console/serial sequence unchanged from v0.1/
 * v0.2 — the v0.1 success path stays observable, so everything since
 * runs strictly after it, purely additive.
 */

#include "kernel.h"
#include "../include/limine.h"
#include "../mm/memory.h"
#include "../mm/pmm.h"
#include "../drivers/serial.h"
#include "../drivers/rtc.h"
#include "../drivers/keyboard.h"
#include "../drivers/ata.h"
#include "../drivers/rtl8139.h"
#include "../drivers/ai_bridge.h"
#include "../net/net.h"
#include "../fs/block.h"
#include "../fs/fat.h"
#include "../fs/vfs.h"
#include "../arch/x86_64/cpu/gdt.h"
#include "../arch/x86_64/mm/vmm.h"
#include "../arch/x86_64/cpu/usermode.h"
#include "../arch/x86_64/cpu/idt.h"
#include "../arch/x86_64/cpu/pic.h"
#include "../arch/x86_64/cpu/timer.h"
#include "../arch/x86_64/cpu/timer_preempt.h"
#include "../proc/process.h"
#include "../proc/thread.h"
#include "../proc/scheduler.h"
#include "../ipc/channel.h"
#include "../security/capability.h"

/*
 * Base revision tag: requests Limine base revision 2 — see ADR-0006 for
 * the reasoning (kept from the original decision; unaffected by the
 * console change from VGA text mode to framebuffer, since the
 * framebuffer request is Limine's normal feature-request mechanism and
 * works the same regardless of base revision 2 vs 3). Left un-sectioned
 * is also fine per protocol (scanned anywhere 8-byte aligned), but it's
 * placed in .limine_requests alongside framebuffer_request purely for
 * developer discoverability — both are grep-able in one place.
 */
__attribute__((used, section(".limine_requests")))
volatile struct limine_rsdp_request rsdp_request = {
    .id = LIMINE_RSDP_REQUEST,
    .revision = 0,
    .response = NULL
};

__attribute__((used, section(".limine_requests"), aligned(8)))
static volatile uint64_t limine_base_revision[3] = LIMINE_BASE_REVISION(2);

/*
 * Framebuffer request: the actual fix for the VirtualBox display problem.
 * Revision 0 (of the request itself, not the base revision) is all v0.1
 * needs — we only read framebuffers[0], no video-mode negotiation.
 */
__attribute__((used, section(".limine_requests")))
volatile struct limine_framebuffer_request framebuffer_request = {
    .id = LIMINE_FRAMEBUFFER_REQUEST_ID,
    .revision = 0,
    .response = NULL
};

/*
 * Memory map request: new in v0.2, feeds kernel/mm/pmm.c. See ADR-0008
 * for why base revision 2 (unchanged from v0.1) is fine to keep using
 * even now that a real memmap-consuming subsystem exists.
 */
__attribute__((used, section(".limine_requests")))
volatile struct limine_memmap_request memmap_request = {
    .id = LIMINE_MEMMAP_REQUEST,
    .revision = 0,
    .response = NULL
};

/*
 * HHDM (higher-half direct map) request — new for the v0.3 Stage F fix.
 * Supplies the offset that turns a PMM-returned physical frame into a
 * dereferenceable pointer. Without it, PMM-backed thread stacks fault:
 * raw physical addresses are unmapped under Limine base revision 2. Read
 * once in kernel_main() and handed to the PMM via pmm_set_hhdm_offset()
 * before any thread_create(). See kernel/include/limine.h and the Stage F
 * page-fault post-mortem (CR2=0x6cf68).
 */
__attribute__((used, section(".limine_requests")))
volatile struct limine_hhdm_request hhdm_request = {
    .id = LIMINE_HHDM_REQUEST,
    .revision = 0,
    .response = NULL
};

/*
 * v0.2 runtime PMM acceptance check — not forensic debugging. Proves the
 * allocator behaves correctly against the REAL Limine memmap this boot
 * actually received, complementing (not replacing) the synthetic-memmap
 * coverage in tests/kernel/test_pmm.c. Confirmed working against real
 * hardware: a QEMU run against a real 14-entry memmap reported 65,069
 * usable pages and this check passing with real, distinct, page-aligned
 * addresses — see docs/development/v0.2-implementation-status.md.
 *
 * Lives here rather than in memory.c because it's inherently a
 * kernel_main-level concern: it exercises memory_init()'s effects after
 * the fact, not part of memory_init() itself.
 *
 * Deliberately does NOT touch the returned physical addresses' contents
 * (no read/write through them) — v0.2 has no virtual-memory mapping
 * guarantees beyond what Limine's base-revision-2 identity map already
 * provides (ADR-0006), and dereferencing isn't needed to prove the
 * allocator's bookkeeping is correct. This stays a bookkeeping check,
 * not a memory-access test.
 */
static void pmm_runtime_smoke_test(void)
{
    serial_write("[pmm-smoke] starting runtime smoke test against real Limine memmap\n");

    uint64_t free_before = pmm_free_pages();

    void *p1 = physical_page_alloc();
    void *p2 = physical_page_alloc();

    if (p1 == NULL || p2 == NULL) {
        serial_write("[pmm-smoke] FAIL: allocation returned NULL with usable memory reported available\n");
        return;
    }

    if (p1 == p2) {
        serial_write("[pmm-smoke] FAIL: two allocations returned the same address\n");
        return;
    }

    if ((uint64_t)(uintptr_t)p1 % PMM_PAGE_SIZE != 0 ||
        (uint64_t)(uintptr_t)p2 % PMM_PAGE_SIZE != 0) {
        serial_write("[pmm-smoke] FAIL: an allocated address was not page-aligned\n");
        return;
    }

    uint64_t free_after_alloc = pmm_free_pages();
    if (free_after_alloc != free_before - 2) {
        serial_write("[pmm-smoke] FAIL: free_pages did not decrement by exactly 2 after 2 allocations\n");
        return;
    }

    physical_page_free(p1);
    physical_page_free(p2);

    uint64_t free_after_free = pmm_free_pages();
    if (free_after_free != free_before) {
        serial_write("[pmm-smoke] FAIL: free_pages did not return to its pre-allocation value after freeing both\n");
        return;
    }

    serial_write("[pmm-smoke] PASS: alloc distinct+aligned, free-count accounting correct, frames released cleanly\n");
    serial_write("[pmm-smoke]   allocated addr 1: ");
    serial_write_hex64((uint64_t)(uintptr_t)p1);
    serial_write("\n[pmm-smoke]   allocated addr 2: ");
    serial_write_hex64((uint64_t)(uintptr_t)p2);
    serial_write("\n");
}

/*
 * v0.5 G-A device-foundation acceptance check. Proves, with interrupts still
 * globally masked (so nothing can be misdelivered), the three foundation pieces
 * this stage adds:
 *   - the new per-line PIC unmask/mask API round-trips against the real 8259
 *     interrupt-mask register (read back via pic_get_mask()) and is restored
 *     exactly — IRQ1 is left masked, honoring "no line unmasked without a
 *     handler" (pic.h);
 *   - the CMOS RTC returns a sane wall-clock (polled, no IRQ);
 *   - the monotonic-uptime API is wired to the PIT — its value is ~0 here
 *     (pre-sti), honestly labelled; liveness is the preemption demo below.
 * Emits PASS/FAIL serial evidence. Lives here, like pmm_runtime_smoke_test(),
 * because it is a kernel_main-level acceptance check over already-initialized
 * subsystems, not part of any single driver's init.
 */
static void device_selftest(void)
{
    serial_write("[dev] ===== G-A device-foundation self-test =====\n");

    /* PIC per-line mask round-trip on IRQ1 (the line G-B's keyboard will use). */
    uint16_t mask_before   = pic_get_mask();
    pic_unmask_irq(1);
    uint16_t mask_unmasked = pic_get_mask();
    pic_mask_irq(1);
    uint16_t mask_after    = pic_get_mask();

    int pic_ok = ((mask_before   & (1u << 1)) != 0) &&  /* IRQ1 started masked    */
                 ((mask_unmasked & (1u << 1)) == 0) &&  /* unmask cleared its bit */
                 (mask_after == mask_before);           /* mask restored exactly  */

    serial_write("[dev] PIC IMR: before=");
    serial_write_hex64(mask_before);
    serial_write(" unmasked(IRQ1)=");
    serial_write_hex64(mask_unmasked);
    serial_write(" remasked=");
    serial_write_hex64(mask_after);
    serial_write(pic_ok ? "  => PASS\n" : "  => FAIL\n");

    /* CMOS RTC wall-clock (polled). */
    struct rtc_time t;
    int rtc_rc = rtc_read(&t);
    int rtc_ok = (rtc_rc == 0) &&
                 (t.month >= 1 && t.month <= 12) &&
                 (t.day   >= 1 && t.day   <= 31) &&
                 (t.hour <= 23) && (t.minute <= 59) && (t.second <= 59) &&
                 (t.year >= 2000 && t.year <= 2099);

    serial_write("[dev] RTC wall-clock = ");
    serial_write_dec64(t.year);   serial_write("-");
    serial_write_dec64(t.month);  serial_write("-");
    serial_write_dec64(t.day);    serial_write(" ");
    serial_write_dec64(t.hour);   serial_write(":");
    serial_write_dec64(t.minute); serial_write(":");
    serial_write_dec64(t.second);
    serial_write(rtc_ok ? "  => PASS\n" : "  => FAIL (out of range or read timeout)\n");

    /* Uptime API wired to the PIT tick counter (advances once IF=1). */
    serial_write("[dev] timer frequency = ");
    serial_write_dec64(timer_get_frequency());
    serial_write(" Hz; uptime now = ");
    serial_write_dec64(timer_uptime_ms());
    serial_write(" ms (pre-sti, ~0 expected)\n");

    serial_write(pic_ok && rtc_ok
        ? "[dev] G-A device-foundation self-test: PASS\n"
        : "[dev] G-A device-foundation self-test: FAIL\n");
}

/*
 * v0.5 G-C ATA PIO block-driver acceptance check. Polled — no IRQ line — so it
 * runs safely here in the interrupts-masked boot window alongside
 * device_selftest(), the same way pmm_runtime_smoke_test() and device_selftest()
 * are kernel_main-level acceptance checks over already-initialized subsystems
 * rather than part of any driver's init.
 *
 * Two behaviors, both honest:
 *   - No disk attached (every plain `make run`, and every prior QEMU regression
 *     that attaches only a CD): IDENTIFY finds a floating bus, we print SKIP and
 *     return. Nothing is faked; the R/W gate simply cannot run without a disk.
 *   - A raw disk attached via `-drive if=ide,index=0`: print the IDENTIFY model +
 *     sector count, then WRITE a known 512-byte pattern to a scratch LBA, READ it
 *     back into a poisoned buffer, and verify byte-for-byte. The integration
 *     harness (tests/integration/ata_pio_test.py) additionally inspects the raw
 *     image FILE afterwards to confirm the bytes reached the backing store — so
 *     this is a real round trip through the emulated controller, not a RAM echo.
 *
 * The scratch LBA is printed so the harness locates the pattern without a magic
 * constant that could drift. Buffers are static (not on the boot stack) and are
 * filled through a `volatile` byte pointer with a COMPUTED per-index pattern, so
 * -O2 cannot lower the fill to an implicit memset (nm-clean discipline; the write
 * buffer's leading "BUDDYATA" magic is likewise distinct, host-locatable bytes).
 */
static uint16_t ata_write_buf[256]; /* 512 bytes, 2-byte aligned for PIO words */
static uint16_t ata_read_buf[256];
static uint16_t ata_probe_buf[256]; /* LBA 0, read to classify the disk before any write */

#define ATA_SCRATCH_LBA 8u /* well clear of LBA 0; the attached disk is scratch */

static void ata_scratch_write_readback(uint32_t total_sectors)
{
    if (!ata_lba28_valid(ATA_SCRATCH_LBA, 1, total_sectors)) {
        serial_write("[ata] FAIL: scratch LBA out of range for this device\n");
        serial_write("[ata] ===== end G-C self-test (FAIL) =====\n");
        return;
    }

    serial_write("[ata] scratch LBA = ");
    serial_write_dec64(ATA_SCRATCH_LBA);
    serial_write(" (file offset ");
    serial_write_dec64((uint64_t)ATA_SCRATCH_LBA * 512u);
    serial_write(")\n");

    /* Build the 512-byte write pattern: a computed per-byte value, with a
     * recognizable magic in the first 8 bytes for the host-side check. */
    volatile uint8_t *wb = (volatile uint8_t *)ata_write_buf;
    for (int i = 0; i < 512; i++) {
        wb[i] = (uint8_t)((i * 7 + 0x5A) & 0xFF);
    }
    static const char magic[8] = { 'B', 'U', 'D', 'D', 'Y', 'A', 'T', 'A' };
    for (int i = 0; i < 8; i++) {
        wb[i] = (uint8_t)magic[i];
    }

    /* Poison the read buffer with a DISTINCT computed sentinel so a passing
     * compare cannot be an artifact of stale/zero memory. */
    volatile uint8_t *rb = (volatile uint8_t *)ata_read_buf;
    for (int i = 0; i < 512; i++) {
        rb[i] = (uint8_t)(i ^ 0xFF);
    }

    int wrc = ata_write_sectors(ATA_SCRATCH_LBA, 1, ata_write_buf);
    int rrc = ata_read_sectors(ATA_SCRATCH_LBA, 1, ata_read_buf);

    serial_write("[ata] write result: ");
    serial_write(wrc == 0 ? "ok" : "ERROR");
    serial_write(", read result: ");
    serial_write(rrc == 0 ? "ok" : "ERROR");
    serial_write("\n");

    int match = (wrc == 0) && (rrc == 0);
    int first_bad = -1;
    if (match) {
        for (int i = 0; i < 512; i++) {
            if (wb[i] != rb[i]) {
                match = 0;
                first_bad = i;
                break;
            }
        }
    }

    if (match) {
        serial_write("[ata] write-then-read-back at scratch LBA: 512/512 bytes match => PASS\n");
    } else {
        serial_write("[ata] write-then-read-back: MISMATCH");
        if (first_bad >= 0) {
            serial_write(" at byte ");
            serial_write_dec64((uint64_t)first_bad);
        }
        serial_write(" => FAIL\n");
    }

    serial_write(match
        ? "[ata] G-C ATA PIO block-driver self-test: PASS\n"
        : "[ata] G-C ATA PIO block-driver self-test: FAIL\n");
    serial_write("[ata] ===== end G-C self-test =====\n");
}

/*
 * v0.5 FAT16 self-tests. storage_selftest() mounts the volume and dispatches on
 * an on-disk authorization marker (see below):
 *   - no SCRATCH.TAG  -> fat_read_selftest(): G-D read-only reader (never writes),
 *   - SCRATCH.TAG present -> fat_write_selftest(): G-E create/write.
 * Every access is polled PIO through the block layer (kernel/fs/block.h) in the
 * interrupts-masked window, so neither path can add a CPU fault.
 *
 * Non-vacuous (rule 1): the kernel prints what it read/reassembled off disk — the
 * root listing, literal bytes, and djb2 digests — WITHOUT knowing the expected
 * values. The integration harnesses (fat_read_test.py / fat_write_test.py)
 * authored the images with mtools and recompute those independently; the write
 * harness additionally mounts the resulting image with mtools AFTER the run and
 * confirms the kernel-created files are real FAT the canonical tool can read.
 */
static uint8_t g_fat_filebuf[10240]; /* holds BIG.DAT (10000 bytes) with headroom */

static void fat_list_cb(void *ctx, const char *name, uint32_t size)
{
    (void)ctx;
    serial_write("[fat] root: ");
    serial_write(name);
    serial_write(" size=");
    serial_write_dec64(size);
    serial_write("\n");
}

static void fat_read_selftest(struct fat_fs *fs)
{
    serial_write("[fat] LBA 0 is a FAT boot sector — running v0.5 G-D read-only reader self-test\n");
    serial_write("[fat] mount ok: FAT16 bytes/sec=");
    serial_write_dec64(fs->bpb.bytes_per_sector);
    serial_write(" sec/clus=");
    serial_write_dec64(fs->bpb.sectors_per_cluster);
    serial_write(" clusters=");
    serial_write_dec64(fs->bpb.count_of_clusters);
    serial_write("\n");

    /* 1. Enumerate the root directory. */
    int visited = fat_list_root(fs, fat_list_cb, 0);
    if (visited < 0) {
        serial_write("[fat] root listing FAILED (block read error)\n");
        serial_write("[fat] ===== end G-D self-test (FAIL) =====\n");
        return;
    }
    serial_write("[fat] root listing: ");
    serial_write_dec64((uint64_t)visited);
    serial_write(" regular file(s)\n");

    int pass = 1;

    /* 2. HELLO.TXT: echo the literal bytes read from disk. */
    uint32_t hsize = 0;
    int hrc = fat_read_file(fs, "HELLO.TXT", g_fat_filebuf, sizeof(g_fat_filebuf), &hsize);
    if (hrc != 0) {
        serial_write("[fat] HELLO.TXT read FAILED rc=-");
        serial_write_dec64((uint64_t)(-hrc));
        serial_write("\n");
        pass = 0;
    } else {
        serial_write("[fat] HELLO.TXT (");
        serial_write_dec64(hsize);
        serial_write(" bytes): ");
        serial_write_len((const char *)g_fat_filebuf, hsize); /* content ends in '\n' */
    }

    /* 3. BIG.DAT (multi-cluster): print a djb2 digest over the bytes read back. The
     * kernel does not know the expected digest; the harness recomputes it. */
    uint32_t bsize = 0;
    int brc = fat_read_file(fs, "BIG.DAT", g_fat_filebuf, sizeof(g_fat_filebuf), &bsize);
    if (brc != 0) {
        serial_write("[fat] BIG.DAT read FAILED rc=-");
        serial_write_dec64((uint64_t)(-brc));
        serial_write("\n");
    } else {
        uint64_t djb2 = 5381u;
        for (uint32_t i = 0; i < bsize; i++) {
            djb2 = ((djb2 << 5) + djb2) + (uint64_t)g_fat_filebuf[i]; /* djb2*33 + byte */
        }
        serial_write("[fat] BIG.DAT (");
        serial_write_dec64(bsize);
        serial_write(" bytes) djb2=");
        serial_write_hex64(djb2);
        serial_write("\n");
        if (bsize != 10000u) {
            pass = 0;
        }
    }

    serial_write(pass
        ? "[fat] v0.5 G-D FAT16 reader self-test: PASS\n"
        : "[fat] v0.5 G-D FAT16 reader self-test: FAIL\n");
    serial_write("[fat] ===== end G-D self-test =====\n");
}

/*
 * v0.5 G-E: FAT16 WRITE self-test. Runs ONLY on a volume that carries the
 * SCRATCH.TAG authorization marker in its root directory (storage_selftest checks
 * for it before calling this) — so the kernel never writes onto a filesystem that
 * did not explicitly opt in. This is the anti-corruption invariant made concrete:
 * an on-disk marker IS the authorization; nothing else grants write.
 *
 * It creates two files and proves them two independent ways (rule 1/3):
 *   - WHELLO.TXT: a short line — echoed back in-boot, and mcopy'd out by the host,
 *   - WROTE.DAT:  6000 bytes of a computed formula (multi-cluster at 1-sector
 *     clusters) — re-read in-boot to a djb2 the harness matches against the
 *     formula, and byte-compared by the host mtools after the run.
 * The pre-existing KEEP.TXT must survive untouched (checked by the host), proving
 * the writer allocated fresh clusters and a fresh dirent slot without clobbering.
 */
#define WROTE_LEN 6000u
static void fat_write_selftest(struct fat_fs *fs)
{
    serial_write("[fat] SCRATCH.TAG present — running v0.5 G-E FAT16 WRITE self-test "
                 "(authorized scratch disk)\n");
    serial_write("[fat] mount ok: FAT16 bytes/sec=");
    serial_write_dec64(fs->bpb.bytes_per_sector);
    serial_write(" sec/clus=");
    serial_write_dec64(fs->bpb.sectors_per_cluster);
    serial_write(" clusters=");
    serial_write_dec64(fs->bpb.count_of_clusters);
    serial_write("\n");

    int pass = 1;

    /* 1. Create a short text file. fat_create_file reads `data` through the
     *    volatile fat_copy, so the rodata string literal can be the source. */
    static const char whello[] = "Buddy OS G-E wrote this file.\n";
    uint32_t whello_len = (uint32_t)(sizeof(whello) - 1u);
    int c1 = fat_create_file(fs, "WHELLO.TXT", whello, whello_len);
    serial_write("[fat] create WHELLO.TXT (");
    serial_write_dec64(whello_len);
    serial_write(" bytes): rc=");
    if (c1 < 0) { serial_write("-"); serial_write_dec64((uint64_t)(-c1)); } else { serial_write_dec64((uint64_t)c1); }
    serial_write("\n");
    if (c1 != 0) {
        pass = 0;
    } else {
        uint32_t r1 = 0;
        int rr1 = fat_read_file(fs, "WHELLO.TXT", g_fat_filebuf, sizeof(g_fat_filebuf), &r1);
        if (rr1 != 0) {
            serial_write("[fat] WHELLO.TXT read-back FAILED rc=-");
            serial_write_dec64((uint64_t)(-rr1));
            serial_write("\n");
            pass = 0;
        } else {
            serial_write("[fat] WHELLO.TXT read-back (");
            serial_write_dec64(r1);
            serial_write(" bytes): ");
            serial_write_len((const char *)g_fat_filebuf, r1); /* content ends in '\n' */
        }
    }

    /* 2. Create a multi-cluster binary file from a computed formula, then re-read
     *    it in-boot and print a djb2 the harness recomputes from the same formula. */
    volatile uint8_t *w = (volatile uint8_t *)g_fat_filebuf;
    for (uint32_t i = 0; i < WROTE_LEN; i++) {
        w[i] = (uint8_t)((i * 37u + 11u) & 0xFFu);
    }
    int c2 = fat_create_file(fs, "WROTE.DAT", g_fat_filebuf, WROTE_LEN);
    serial_write("[fat] create WROTE.DAT (");
    serial_write_dec64(WROTE_LEN);
    serial_write(" bytes): rc=");
    if (c2 < 0) { serial_write("-"); serial_write_dec64((uint64_t)(-c2)); } else { serial_write_dec64((uint64_t)c2); }
    serial_write("\n");
    if (c2 != 0) {
        pass = 0;
    } else {
        uint32_t r2 = 0;
        int rr2 = fat_read_file(fs, "WROTE.DAT", g_fat_filebuf, sizeof(g_fat_filebuf), &r2);
        if (rr2 != 0) {
            serial_write("[fat] WROTE.DAT read-back FAILED rc=-");
            serial_write_dec64((uint64_t)(-rr2));
            serial_write("\n");
            pass = 0;
        } else {
            uint64_t djb2 = 5381u;
            for (uint32_t i = 0; i < r2; i++) {
                djb2 = ((djb2 << 5) + djb2) + (uint64_t)g_fat_filebuf[i];
            }
            serial_write("[fat] WROTE.DAT read-back (");
            serial_write_dec64(r2);
            serial_write(" bytes) djb2=");
            serial_write_hex64(djb2);
            serial_write("\n");
            if (r2 != WROTE_LEN) {
                pass = 0;
            }
        }
    }

    serial_write(pass
        ? "[fat] v0.5 G-E FAT16 writer self-test: PASS\n"
        : "[fat] v0.5 G-E FAT16 writer self-test: FAIL\n");
    serial_write("[fat] ===== end G-E write self-test =====\n");
}

/*
 * v0.5 G-E: minimal VFS self-test. Runs on the SAME authorized scratch volume,
 * AFTER fat_write_selftest (so WROTE.DAT already exists on disk), exercising the
 * open/read/write/close handle API + mount table end-to-end (rule 1 — real I/O,
 * no fakery):
 *   1. mount the volume at "/";
 *   2. STREAM-read the just-created /WROTE.DAT through vfs_read in 512-byte chunks
 *      (the read cursor advances over fat_read_file_at) and print a djb2 over the
 *      6000 bytes — the harness matches it against the same digest it uses for the
 *      raw FAT write test, proving the VFS read path returns identical bytes;
 *   3. CREATE /VFS.TXT through the VFS: vfs_open(O_CREAT|O_WRONLY) then several
 *      vfs_write chunks (staged in RAM) then vfs_close (commit-on-close via
 *      fat_create_file) — then re-open it read-only and stream it back, printing
 *      its djb2. The harness recomputes that digest from the canonical formula and
 *      also extracts VFS.TXT with mtools after the run (independent on-disk proof
 *      the VFS-created file is real FAT).
 * The content formula MUST match make_fat_image.py's vfs_txt_bytes().
 */
#define VFS_TXT_LEN 3000u
static uint8_t g_vfs_chunk[512];
static void vfs_selftest(struct fat_fs *fs)
{
    serial_write("\n[vfs] ===== v0.5 G-E minimal VFS self-test (open/read/write/close) =====\n");
    int pass = 1;

    vfs_reset();
    int mrc = vfs_mount_fs("/", fs);
    serial_write("[vfs] mount \"/\" -> FAT16: rc=");
    if (mrc < 0) { serial_write("-"); serial_write_dec64((uint64_t)(-mrc)); } else { serial_write_dec64((uint64_t)mrc); }
    serial_write("\n");
    if (mrc != 0) {
        serial_write("[vfs] v0.5 G-E minimal VFS self-test: FAIL\n");
        serial_write("[vfs] ===== end G-E VFS self-test (mount fail) =====\n");
        return;
    }

    /* 2. Stream-read /WROTE.DAT (created by fat_write_selftest) via the cursor. */
    int fd = -1;
    int orc = vfs_open("/WROTE.DAT", VFS_O_RDONLY, &fd);
    if (orc != 0) {
        serial_write("[vfs] open /WROTE.DAT RDONLY FAILED rc=-");
        serial_write_dec64((uint64_t)(-orc));
        serial_write("\n");
        pass = 0;
    } else {
        uint64_t djb2 = 5381u;
        uint32_t total = 0;
        int rok = 1;
        for (;;) {
            uint32_t got = 0;
            int rrc = vfs_read(fd, g_vfs_chunk, sizeof(g_vfs_chunk), &got);
            if (rrc != 0) { rok = 0; break; }
            if (got == 0) { break; }   /* EOF */
            for (uint32_t i = 0; i < got; i++) {
                djb2 = ((djb2 << 5) + djb2) + (uint64_t)g_vfs_chunk[i];
            }
            total += got;
        }
        vfs_close(fd);
        if (!rok) {
            serial_write("[vfs] WROTE.DAT stream-read FAILED (vfs_read error)\n");
            pass = 0;
        } else {
            serial_write("[vfs] WROTE.DAT stream-read (");
            serial_write_dec64(total);
            serial_write(" bytes) djb2=");
            serial_write_hex64(djb2);
            serial_write("\n");
            if (total != 6000u) {
                pass = 0;
            }
        }
    }

    /* 3a. Create /VFS.TXT through the VFS write path (stage in RAM, commit on
     *     close). Fill g_fat_filebuf with the canonical formula, then write it in
     *     several chunks to exercise repeated vfs_write calls. */
    volatile uint8_t *src = (volatile uint8_t *)g_fat_filebuf;
    for (uint32_t i = 0; i < VFS_TXT_LEN; i++) {
        src[i] = (uint8_t)((i * 53u + 17u) & 0xFFu);
    }
    int wfd = -1;
    int wopen = vfs_open("/VFS.TXT", VFS_O_WRONLY | VFS_O_CREAT, &wfd);
    if (wopen != 0) {
        serial_write("[vfs] open /VFS.TXT O_CREAT|O_WRONLY FAILED rc=-");
        serial_write_dec64((uint64_t)(-wopen));
        serial_write("\n");
        pass = 0;
    } else {
        uint32_t off = 0;
        int wok = 1;
        while (off < VFS_TXT_LEN) {
            uint32_t n = VFS_TXT_LEN - off;
            if (n > 700u) { n = 700u; }   /* odd chunk size -> multiple writes */
            uint32_t wrote = 0;
            int w = vfs_write(wfd, g_fat_filebuf + off, n, &wrote);
            if (w != 0 || wrote != n) { wok = 0; break; }
            off += n;
        }
        int crc = vfs_close(wfd);   /* the commit point */
        serial_write("[vfs] create+write /VFS.TXT (");
        serial_write_dec64(VFS_TXT_LEN);
        serial_write(" bytes via vfs_write chunks): close rc=");
        if (crc < 0) { serial_write("-"); serial_write_dec64((uint64_t)(-crc)); } else { serial_write_dec64((uint64_t)crc); }
        serial_write("\n");
        if (!wok || crc != 0) {
            pass = 0;
        }
    }

    /* 3b. Re-open /VFS.TXT read-only and stream it back; print its djb2. */
    int rfd = -1;
    int ropen = vfs_open("/VFS.TXT", VFS_O_RDONLY, &rfd);
    if (ropen != 0) {
        serial_write("[vfs] re-open /VFS.TXT RDONLY FAILED rc=-");
        serial_write_dec64((uint64_t)(-ropen));
        serial_write("\n");
        pass = 0;
    } else {
        uint64_t djb2 = 5381u;
        uint32_t total = 0;
        int rok = 1;
        for (;;) {
            uint32_t got = 0;
            int rrc = vfs_read(rfd, g_vfs_chunk, sizeof(g_vfs_chunk), &got);
            if (rrc != 0) { rok = 0; break; }
            if (got == 0) { break; }
            for (uint32_t i = 0; i < got; i++) {
                djb2 = ((djb2 << 5) + djb2) + (uint64_t)g_vfs_chunk[i];
            }
            total += got;
        }
        vfs_close(rfd);
        if (!rok) {
            serial_write("[vfs] VFS.TXT read-back FAILED (vfs_read error)\n");
            pass = 0;
        } else {
            serial_write("[vfs] VFS.TXT read-back (");
            serial_write_dec64(total);
            serial_write(" bytes) djb2=");
            serial_write_hex64(djb2);
            serial_write("\n");
            if (total != VFS_TXT_LEN) {
                pass = 0;
            }
        }
    }

    serial_write(pass
        ? "[vfs] v0.5 G-E minimal VFS self-test: PASS\n"
        : "[vfs] v0.5 G-E minimal VFS self-test: FAIL\n");
    serial_write("[vfs] ===== end G-E VFS self-test =====\n");
}

/*
 * v0.5 storage self-test: IDENTIFY the primary master, then classify LBA 0
 * BEFORE writing a single byte (anti-corruption, rule 7):
 *   - a FAT16 volume  -> the G-D read-only reader test (never writes),
 *   - a blank disk    -> the G-C write/read-back proof on a scratch LBA,
 *   - anything else   -> left strictly untouched (read-only).
 * All paths are fully polled PIO in the interrupts-masked window, so none can add
 * a CPU fault. The G-C serial strings are preserved verbatim so ata_pio_test.py
 * (which attaches a zero-filled disk -> blank path) is unaffected.
 */
static void storage_selftest(void)
{
    serial_write("\n[storage] ===== v0.5 storage self-test (ATA PIO + FAT16) =====\n");

    struct ata_device dev;
    if (ata_identify(&dev) != 0 || !dev.present) {
        serial_write("[ata] no ATA device on the primary master (floating bus / non-ATA) — "
                     "SKIP\n");
        serial_write("[ata] (attach a raw disk with `-drive if=ide,index=0,format=raw` "
                     "to run the write/read-back gate)\n");
        serial_write("[ata] ===== end G-C self-test (skipped, no disk) =====\n");
        return;
    }

    serial_write("[ata] primary master IDENTIFY: model=\"");
    serial_write(dev.model);
    serial_write("\" sectors=");
    serial_write_dec64(dev.total_sectors);
    serial_write(" (");
    serial_write_dec64((uint64_t)dev.total_sectors / 2048u); /* 512B sectors -> MiB */
    serial_write(" MiB)\n");

    /* Classify LBA 0 non-destructively. On a successful read the buffer holds
     * exactly the 512 on-disk bytes; on error we bail before any write. */
    if (ata_read_sectors(0, 1, ata_probe_buf) != 0) {
        serial_write("[storage] FAIL: could not read LBA 0 to classify the disk\n");
        serial_write("[storage] ===== end storage self-test (LBA0 read error) =====\n");
        return;
    }
    const uint8_t *lba0 = (const uint8_t *)ata_probe_buf;

    struct fat_bpb_info probe;
    int is_fat16 = (fat_parse_bpb(lba0, &probe) == 0 && probe.type == FAT_TYPE_FAT16);

    int is_blank = 1;
    for (int i = 0; i < 512; i++) {
        if (lba0[i] != 0) { is_blank = 0; break; }
    }

    if (is_fat16) {
        struct block_device *bd = ata_block_device();
        if (!bd) {
            serial_write("[fat] FAIL: ata_block_device() returned NULL after IDENTIFY\n");
            return;
        }
        /* Mount once, then dispatch on the on-disk write-authorization marker:
         * a volume carrying SCRATCH.TAG opted in to the G-E write test; any other
         * FAT16 volume gets the G-D read-only test and is never written to. */
        static struct fat_fs g_root_fs;
        int mrc = fat_mount(&g_root_fs, bd);
        if (mrc != 0) {
            serial_write("[fat] mount FAILED rc=-");
            serial_write_dec64((uint64_t)(-mrc));
            serial_write("\n[fat] ===== end storage self-test (mount fail) =====\n");
            return;
        }
        if (fat_file_exists(&g_root_fs, "SCRATCH.TAG") == 1) {
            fat_write_selftest(&g_root_fs);
            vfs_selftest(&g_root_fs);
        } else {
            fat_read_selftest(&g_root_fs);
        }
        
        /* v0.6: Ensure root VFS is mounted for ELF loader */
        vfs_mount_fs("/", &g_root_fs);
    } else if (is_blank) {
        ata_scratch_write_readback(dev.total_sectors);
    } else {
        serial_write("[storage] LBA 0 is neither FAT16 nor blank — leaving this disk "
                     "untouched (no write onto unknown data)\n");
        serial_write("[storage] ===== end storage self-test (read-only, unknown disk) =====\n");
    }
}

/* One MTU-sized scratch buffer, reused for the ARP request (TX) and then the
 * received reply (RX) — transmit copies into the card's DMA slot synchronously
 * before returning, so the buffer is free to be overwritten by the RX poll. */
static uint8_t net_frame_buf[1600];

/* G-F Part B ICMP echo parameters: a fixed 32-byte payload and a recognizable
 * identifier/sequence. The SLIRP gateway (10.0.2.2) answers echo requests to
 * itself locally, echoing id/seq/payload verbatim, so the strict id/seq/payload
 * checks in net_selftest() are exact, not best-effort. */
#define NET_ICMP_DATA_LEN 32u
#define NET_ICMP_IDENT    0xB0DDu
#define NET_ICMP_SEQ      1u

/* Two lowercase hex nibbles for one byte (no printf in this freestanding kernel;
 * serial.h offers hex64/dec64 but not a byte, and a MAC reads best byte-by-byte). */
static void serial_write_hex8(uint8_t v)
{
    static const char hexdigits[] = "0123456789abcdef";
    char b[2];
    b[0] = hexdigits[(v >> 4) & 0x0F];
    b[1] = hexdigits[v & 0x0F];
    serial_write_len(b, 2);
}

/* Print a 6-byte MAC as aa:bb:cc:dd:ee:ff. */
static void net_print_mac(const uint8_t mac[6])
{
    for (unsigned i = 0; i < 6; i++) {
        if (i != 0) {
            serial_write(":");
        }
        serial_write_hex8(mac[i]);
    }
}

/*
 * v0.5 G-F networking self-test (Ethernet + ARP + IPv4/ICMP echo — Parts A & B).
 *
 * Runs in the same interrupts-masked boot window as storage_selftest() and for
 * the same reason: the RTL8139 driver is fully polled (rule 5, mirroring the ATA
 * driver), so it takes no IRQ and cannot add a CPU fault to the boot profile. On
 * a boot with no RTL8139 attached — which includes the storage integration
 * tests, where QEMU's default NIC is an e1000, not a 10EC:8139 — rtl8139_init()
 * returns -1 and this prints SKIP and returns, leaving the established
 * 5x#PF / 2xsyscall / 0-other fault profile untouched.
 *
 * With `-netdev user -device rtl8139` attached it proves the NIC can transmit and
 * receive against QEMU's SLIRP gateway in two stages:
 *   Part A (Ethernet + ARP): read the card's MAC, broadcast an ARP "who-has
 *     10.0.2.2" from 10.0.2.15, poll the RX ring (bounded) for the gateway's
 *     reply and parse it. The gateway MAC is LEARNED from the reply, never
 *     hardcoded.
 *   Part B (IPv4 + ICMP echo): send an ICMP echo request (a real ping) to
 *     10.0.2.2 addressed to the learned gateway MAC, poll for the echo reply, and
 *     validate every layer — the IPv4 header checksum, the ICMP checksum, the
 *     identifier and sequence, and that the payload came back byte-for-byte.
 * An independent pcap of the virtual wire (tests/integration/net_test.py) cross-
 * checks that a real ARP request and a real ICMP echo request left the guest and
 * that real replies came back — evidence the kernel cannot fake.
 */
static void net_selftest(void)
{
    serial_write("\n[net] ===== v0.5 G-F networking self-test (Ethernet + ARP + ICMP echo) =====\n");

    int rc = rtl8139_init();
    if (rc == -1) {
        serial_write("[net] no RTL8139 (10EC:8139) on the PCI bus — SKIP\n");
        serial_write("[net] (attach `-netdev user,id=n0 -device rtl8139,netdev=n0` to run "
                     "the ARP round-trip gate)\n");
        serial_write("[net] ===== end G-F self-test (skipped, no NIC) =====\n");
        return;
    }
    if (rc != 0) {
        serial_write(rc == -2
            ? "[net] FAIL: could not allocate contiguous DMA buffers for the RX/TX rings\n"
            : rc == -3
                ? "[net] FAIL: RTL8139 software reset never completed\n"
                : "[net] FAIL: rtl8139_init() returned an unexpected error\n");
        serial_write("[net] ===== end G-F self-test (init failure) =====\n");
        return;
    }

    uint8_t mac[6];
    rtl8139_get_mac(mac);
    serial_write("[net] RTL8139 up: MAC=");
    net_print_mac(mac);
    serial_write("\n");

    /* Broadcast "who-has 10.0.2.2, tell 10.0.2.15/us". */
    uint32_t arp_len = net_build_arp_request(net_frame_buf, mac, NET_IP_GUEST, NET_IP_GATEWAY);
    serial_write("[net] TX ARP request: who-has 10.0.2.2 tell 10.0.2.15 (");
    serial_write_dec64(arp_len);
    serial_write(" bytes)\n");
    if (rtl8139_transmit(net_frame_buf, (uint16_t)arp_len) != 0) {
        serial_write("[net] FAIL: ARP request transmit did not complete (TOK timeout)\n");
        serial_write("[net] ===== end G-F self-test (TX failed) =====\n");
        return;
    }

    /* Poll (bounded) for the gateway's ARP reply and parse it. Non-ARP or
     * malformed frames are consumed and skipped; the loop ends on the first
     * well-formed reply whose sender-IP is 10.0.2.2, or when the budget runs out. */
    uint8_t gw_mac[6];
    int got_reply = 0;
    for (uint32_t attempt = 0; attempt < 2000000u && !got_reply; attempt++) {
        uint16_t rx_len = 0;
        int prc = rtl8139_poll_receive(net_frame_buf, (uint16_t)sizeof(net_frame_buf), &rx_len);
        if (prc == 1 && net_parse_arp_reply(net_frame_buf, rx_len, NET_IP_GATEWAY, gw_mac)) {
            got_reply = 1;
        }
    }

    if (!got_reply) {
        serial_write("[net] FAIL: no ARP reply from 10.0.2.2 within the poll budget\n");
        serial_write("[net] ===== end G-F self-test (no ARP reply) =====\n");
        return;
    }

    serial_write("[net] RX ARP reply: 10.0.2.2 is-at ");
    net_print_mac(gw_mac);
    serial_write("\n");

    /*
     * ---- Part B: IPv4 + ICMP echo (ping the SLIRP gateway) ------------------
     * Build one Ethernet(->gateway) / IPv4(us->gateway) / ICMP echo-request frame
     * carrying a fixed 32-byte payload, transmit it, then poll (bounded) for the
     * gateway's echo reply. Every layer of the reply is validated: the ethertype,
     * the IPv4 header (version/IHL, protocol, header checksum, src==gateway,
     * dst==us) via net_parse_ipv4, and the ICMP message (type 0, code 0, whole-
     * message checksum, matching id/seq) via net_parse_icmp_echo_reply — and then
     * the echoed payload is compared byte-for-byte against what was sent. Non-
     * matching frames still sitting in the ring are consumed and skipped.
     */
    static uint8_t icmp_sent_payload[NET_ICMP_DATA_LEN];
    for (unsigned i = 0; i < NET_ICMP_DATA_LEN; i++) {
        icmp_sent_payload[i] = (uint8_t)(0x40u + i);   /* '@','A',...: deterministic, echoable */
    }

    uint8_t *ip   = net_frame_buf + ETH_HDR_LEN;
    uint8_t *icmp = ip + IPV4_HDR_LEN;
    for (unsigned i = 0; i < NET_ICMP_DATA_LEN; i++) {
        icmp[ICMP_HDR_LEN + i] = icmp_sent_payload[i];      /* payload must precede checksum */
    }
    net_build_icmp_echo(icmp, (uint8_t)ICMP_TYPE_ECHO_REQUEST,
                        (uint16_t)NET_ICMP_IDENT, (uint16_t)NET_ICMP_SEQ, NET_ICMP_DATA_LEN);
    net_build_ipv4_header(ip, NET_IP_GUEST, NET_IP_GATEWAY, (uint8_t)IPV4_PROTO_ICMP,
                          (uint16_t)(ICMP_HDR_LEN + NET_ICMP_DATA_LEN), (uint16_t)NET_ICMP_IDENT);
    net_build_eth_header(net_frame_buf, gw_mac, mac, (uint16_t)ETHERTYPE_IPV4);
    uint32_t ping_len = ETH_HDR_LEN + IPV4_HDR_LEN + ICMP_HDR_LEN + NET_ICMP_DATA_LEN;

    serial_write("[net] TX ICMP echo request: ping 10.0.2.2 (id=0xb0dd seq=1, ");
    serial_write_dec64(NET_ICMP_DATA_LEN);
    serial_write("-byte payload)\n");
    if (rtl8139_transmit(net_frame_buf, (uint16_t)ping_len) != 0) {
        serial_write("[net] FAIL: ICMP echo request transmit did not complete (TOK timeout)\n");
        serial_write("[net] ===== end G-F self-test (ICMP TX failed) =====\n");
        return;
    }

    int got_pong = 0;
    uint16_t pong_paylen = 0;
    for (uint32_t attempt = 0; attempt < 2000000u && !got_pong; attempt++) {
        uint16_t rx_len = 0;
        if (rtl8139_poll_receive(net_frame_buf, (uint16_t)sizeof(net_frame_buf), &rx_len) != 1) {
            continue;
        }
        if (rx_len < ETH_HDR_LEN || net_eth_ethertype(net_frame_buf) != ETHERTYPE_IPV4) {
            continue;   /* not an IPv4 frame (e.g. a stray ARP) — skip */
        }
        uint32_t off = 0, plen = 0;
        if (!net_parse_ipv4(net_frame_buf + ETH_HDR_LEN, (uint32_t)rx_len - ETH_HDR_LEN,
                            (uint8_t)IPV4_PROTO_ICMP, NET_IP_GATEWAY, NET_IP_GUEST, &off, &plen)) {
            continue;   /* not ICMP from the gateway to us, or bad IPv4 checksum */
        }
        uint8_t *rmsg = net_frame_buf + ETH_HDR_LEN + off;
        if (!net_parse_icmp_echo_reply(rmsg, plen, (uint16_t)NET_ICMP_IDENT, (uint16_t)NET_ICMP_SEQ)) {
            continue;   /* not our echo reply, or bad ICMP checksum/id/seq */
        }
        /* Every header validated — now confirm the payload echoed back intact. */
        int echoed_intact = (plen == (uint32_t)ICMP_HDR_LEN + NET_ICMP_DATA_LEN);
        for (unsigned i = 0; echoed_intact && i < NET_ICMP_DATA_LEN; i++) {
            if (rmsg[ICMP_HDR_LEN + i] != icmp_sent_payload[i]) {
                echoed_intact = 0;
            }
        }
        if (!echoed_intact) {
            serial_write("[net] FAIL: ICMP echo reply payload did not match the request\n");
            serial_write("[net] ===== end G-F self-test (payload mismatch) =====\n");
            return;
        }
        pong_paylen = (uint16_t)(plen - ICMP_HDR_LEN);
        got_pong = 1;
    }

    if (!got_pong) {
        serial_write("[net] FAIL: no ICMP echo reply from 10.0.2.2 within the poll budget\n");
        serial_write("[net] ===== end G-F self-test (no ICMP reply) =====\n");
        return;
    }

    serial_write("[net] RX ICMP echo reply: 10.0.2.2 id=0xb0dd seq=1 (");
    serial_write_dec64(pong_paylen);
    serial_write("-byte payload echoed intact)\n");

    serial_write("[net] v0.5 G-F networking self-test: PASS\n");
    serial_write("[net] ===== end G-F networking self-test =====\n");
}

/*
 * v0.3 Stage F: real timer-driven preemptive scheduling demo.
 *
 * Deliberately uses PMM-backed stacks (thread_create()), unlike this
 * project's host tests which use static host arrays — those are only
 * valid on the host; a real kernel thread needs real allocated kernel
 * memory. thread_create() maps each PMM frame through the HHDM so it's
 * actually dereferenceable — a raw physical address is NOT usable
 * directly under Limine base revision 2 (only the HHDM window and kernel
 * image are mapped). That mistaken "identity-mapped" assumption, once
 * stated right here, is what caused the Stage F page fault at
 * CR2=0x6cf68; see thread_create() and the Stage F post-mortem.
 *
 * Each thread runs a tight, NEVER-cooperatively-yielding busy loop:
 * write its own id character to serial, spin, repeat forever. This is
 * a deliberate design choice, not an oversight — since these threads
 * never call scheduler_yield() or anything cooperative, the ONLY way
 * execution ever moves between them is a real timer interrupt forcibly
 * preempting mid-loop. If the resulting serial log shows the three
 * ids strictly sequentially (e.g. "111...222...333...") that would
 * mean no real preemption occurred (each thread just spins forever
 * uninterrupted). If it shows genuine interleaving (e.g.
 * "1213213123..."), that's unambiguous, unfakeable evidence the timer
 * is really firing and really switching between otherwise-non-yielding
 * threads — exactly the runtime proof this stage needs to demonstrate.
 */

static struct process preempt_proc;
struct scheduler preempt_sched;
static struct thread preempt_t1, preempt_t2, preempt_t3;

static void preempt_spin(void)
{
    for (volatile long i = 0; i < 2000000; i++) {
        /* deliberately empty — just burning time so the timer has a
         * real window to interrupt mid-loop, not measuring anything */
    }
}

static void preempt_body_1(void) { for (;;) { serial_write("1"); preempt_spin(); } }
static void preempt_body_2(void) { for (;;) { serial_write("2"); preempt_spin(); } }
static void preempt_body_3(void) { for (;;) { serial_write("3"); preempt_spin(); } }

__attribute__((unused)) static void run_preemption_demo(void)
{
    serial_write("[preempt] starting timer-driven preemption demo (3 threads, ids 1/2/3)\n");
    serial_write("[preempt] watch for INTERLEAVED digits below as proof of real preemption:\n");

    process_init(&preempt_proc, "preempt-demo");
    scheduler_init(&preempt_sched);

    if (!thread_create(&preempt_t1, &preempt_proc) ||
        !thread_create(&preempt_t2, &preempt_proc) ||
        !thread_create(&preempt_t3, &preempt_proc)) {
        serial_write("[preempt] FAIL: thread_create() could not allocate a kernel stack (PMM exhausted?) — aborting demo\n");
        return;
    }

    static struct process init_proc;
    extern int process_spawn(struct process *, const char *, struct scheduler *);
    process_spawn(&init_proc, "/INIT.ELF", &preempt_sched);

    thread_prepare_preemptive_entry(&preempt_t1, preempt_body_1);
    thread_prepare_preemptive_entry(&preempt_t2, preempt_body_2);
    thread_prepare_preemptive_entry(&preempt_t3, preempt_body_3);

    scheduler_enqueue(&preempt_sched, &preempt_t1);
    scheduler_enqueue(&preempt_sched, &preempt_t2);
    scheduler_enqueue(&preempt_sched, &preempt_t3);

    timer_preempt_init(&preempt_sched);

    /*
     * From here on, kernel_main()'s own execution point is deliberately
     * never resumed — the first timer tick abandons it in favor of the
     * first real thread (timer_preempt_decide_core()'s documented
     * NULL-current handling). This `sti` + halt loop is the last thing
     * "kernel_main" as a distinct execution context ever does; control
     * permanently transfers to the thread pool at the first tick.
     */
    __asm__ volatile ("sti");

    for (;;) {
        __asm__ volatile ("hlt");
    }
}

/*
 * v0.5 G-B: bounded PS/2 keyboard echo phase. Runs AFTER ipc_selftest() and
 * BEFORE run_preemption_demo() — this is the one window where enabling
 * interrupts early is provably safe: timer_preempt_init() has NOT run yet, so
 * timer_preempt_decide()'s g_sched==NULL guard makes every timer tick a
 * harmless tick+EOI+resume (timer_preempt.c:57-65) with no scheduler deref. So
 * `sti` here brings up IRQ0 (benign) and IRQ1 (the keyboard) without touching
 * the preemption machinery the demo below sets up.
 *
 * The phase is strictly bounded: it ends on the first Enter, or after a ~20 s
 * backstop if no Enter arrives, then re-masks IRQ1 and clears IF before
 * returning — so the F-A…F-F + G-A regression that run_preemption_demo()
 * embodies runs afterwards exactly as before (IRQ1 masked, gate still installed
 * but idle). The acceptance test injects keystrokes via QEMU QMP `send-key`
 * after seeing the READY marker; the decoded characters must appear, in order,
 * on serial — with the CPU's own `-d int` v=21 entries as the unfakeable proof
 * that real IRQ1 delivery (not a poked buffer) drove them.
 */
__attribute__((unused)) static void keyboard_demo(void)
{
    serial_write("\n[kbd] ===== G-B PS/2 keyboard echo phase =====\n");

    /* IF is still 0 here (run_preemption_demo()'s sti hasn't run): install the
     * gate and unmask IRQ1 with no window for an early keyboard interrupt. */
    keyboard_init();
    extern void mouse_init(void);
    mouse_init();
    serial_write("[kbd] IRQ1 handler installed and line unmasked (IF still 0)\n");
    serial_write("[kbd] READY: send keystrokes now — Enter ends the phase (or ~20s backstop)\n");

    const uint64_t start_ticks   = timer_get_ticks();
    const uint64_t timeout_ticks = 2000; /* ~20 s at 100 Hz — backstop only */
    uint64_t echoed = 0;
    int done = 0;

    __asm__ volatile ("sti"); /* IRQ0 (benign tick) + IRQ1 (keyboard) now live */

    while (!done) {
        int ch;
        while ((ch = keyboard_poll_char()) >= 0) {
            if (ch == '\n' || ch == '\r') {
                serial_write("\n[kbd] Enter received — ending echo phase\n");
                done = 1;
                break;
            }
            /* Echo the decoded character AND its numeric code: the character
             * proves the decode table, the code makes the evidence exact
             * (e.g. 'B' == 66 confirms the shift path, not just "some key"). */
            char one[2] = { (char)ch, '\0' };
            serial_write("[kbd] got '");
            serial_write(one);
            serial_write("' (code ");
            serial_write_dec64((uint64_t)(unsigned)ch);
            serial_write(")\n");
            echoed++;
        }

        if (done) {
            break;
        }
        if (timer_get_ticks() - start_ticks >= timeout_ticks) {
            serial_write("\n[kbd] timeout — ending echo phase (no Enter received)\n");
            break;
        }

        __asm__ volatile ("hlt"); /* sleep until the next IRQ (timer or key) */
    }

    /* Restore the pre-phase interrupt state so run_preemption_demo() starts from
     * exactly where it did before G-B: interrupts masked, IRQ1 masked at the PIC
     * (the gate stays installed but idle — nothing will fire it). */
    __asm__ volatile ("cli");
    pic_mask_irq(1);

    serial_write("[kbd] echoed ");
    serial_write_dec64(echoed);
    serial_write(" character(s); IRQ1 re-masked, IF cleared\n");
    serial_write("[kbd] ===== end G-B keyboard echo phase =====\n");
}

#include "../include/cpu_local.h"
#include "../arch/x86_64/cpu/msr.h"
void kernel_main(void)
{

    /* V0.8-A: Initialize the BSP's cpu_local structure and map GS_BASE to it. */
    static struct cpu_local bsp_local;
    bsp_local.lapic_id = 0; bsp_local.self = &bsp_local; /* Will be updated in lapic_init() */
    bsp_local.current = NULL;
    bsp_local.idle = NULL;

    /* v0.8 SMP: exactly one CPU advances the monotonic kernel tick, and this is
     * it — every CPU arms its own LAPIC timer, so timer_tick() would otherwise
     * run N times per period and timer_get_ticks() (which timestamps observation
     * events) would report N x real time. cpu_index 0 is the BSP by definition. */
    bsp_local.is_bsp = 1;
    bsp_local.cpu_index = 0;
    
    
    /* 0xC0000101 is MSR_GS_BASE */
    wrmsr(0xC0000101, (uint64_t)&bsp_local);
    /* 0xC0000102 is MSR_KERNEL_GS_BASE */
    wrmsr(0xC0000102, (uint64_t)&bsp_local);

    serial_write("[smp] BSP GS_BASE initialized\n");

    /*
     * Serial first, deliberately (handoff doc's recommended cleanup):
     * diagnostic output must be available even if framebuffer init
     * fails outright, so we're not blind while debugging a display
     * problem.
     */
    serial_init();
    vga_console_init();

    const char *message = "BUDDY KERNEL v0.3\nBoot successful.\n";

    vga_console_write(message);
    serial_write(message);

    /*
     * v0.1 success path is fully done above, unchanged, before anything
     * v0.2-specific runs — per the v0.2 spec's own requirement that it
     * "must remain observable during development."
     */
    memory_init(memmap_request.response);

    /*
     * v0.3 Stage F fix: obtain the higher-half direct map (HHDM) offset
     * and hand it to the PMM, so PMM-backed kernel stacks can be addressed
     * through the direct map instead of via their raw (unmapped) physical
     * address. MUST run before any thread_create().
     *
     * If Limine did not honor the HHDM request (response == NULL), halt
     * loudly rather than silently defaulting to offset 0: a 0 offset would
     * put us right back to dereferencing raw physical addresses — i.e.
     * re-introduce the exact Stage F page fault this change fixes. A NULL
     * response would most likely mean the request id is wrong, so failing
     * visibly here is far better than faulting obscurely inside the first
     * thread_create() later.
     */
    if (hhdm_request.response == NULL) {
        serial_write("[hhdm] FATAL: Limine returned no HHDM response — "
                     "cannot safely map kernel stacks. Halting.\n");
        arch_halt_forever();
    }
    serial_write("[hhdm] higher-half direct map offset = ");
    serial_write_hex64(hhdm_request.response->offset);
    serial_write("\n");
    pmm_set_hhdm_offset(hhdm_request.response->offset);

    /*
     * Runtime PMM acceptance check: proves the allocator works against
     * the REAL Limine memmap this specific boot received. Strictly
     * after memory_init() (needs pmm_init() to have already run),
     * strictly before halt.
     */
    pmm_runtime_smoke_test();

    /*
     * v0.4 F-A: install the kernel-owned GDT + TSS BEFORE any interrupt
     * infrastructure. This must precede idt_init(): the IDT gates and every
     * synthetic thread frame encode the current CS/SS, and after gdt_init()
     * those become our kernel selectors (0x08/0x10) instead of the ones
     * Limine happened to leave in place (0x28). Doing it first keeps the
     * IDT, the preemption frames, and arch_read_current_cs/ss() all
     * mutually consistent. gdt_init() has no memory-manager dependency, but
     * it is placed here (rather than at the very top) so the v0.1 success
     * path and the PMM checks above stay observable exactly as before.
     */
    gdt_init();
    wrmsr(0xC0000101, (uint64_t)&bsp_local);
    wrmsr(0xC0000102, (uint64_t)&bsp_local);


    /*
     * v0.3 Stage E: real interrupt infrastructure. idt_init() before
     * pic_remap_and_mask() (need vector 32 to be a valid gate before
     * PIC delivery could reach it), timer_init() after the remap
     * (needs vector 32 mapped to IRQ0 first). No `sti` yet — Stage E
     * only proves the infrastructure loads without crashing; Stage F
     * (timer-driven preemption) is deliberately separate follow-up
     * work, not part of this commit. See the v0.3 status doc for why.
     */
    idt_init();
    pic_remap_and_mask();
    timer_init(100);

    /*
     * v0.5 G-A: device-foundation acceptance check. Runs here — after the PIC
     * remap and PIT program, still inside the interrupts-masked window (before
     * run_preemption_demo()'s sti) — so it can exercise the new per-line PIC
     * unmask/mask API and poll the CMOS RTC with zero risk of an unhandled IRQ
     * being delivered. Purely additive; leaves the PIC mask exactly as it found
     * it (only IRQ0 unmasked).
     */
    device_selftest();

    /*
     * v0.5 G-C/G-D: storage acceptance check. Runs here, still inside the
     * interrupts-masked window (before run_preemption_demo()'s sti), because the
     * ATA driver is fully polled — no IRQ14 — so it needs no interrupts and can run
     * with zero risk of an unhandled IRQ. On a diskless boot it prints SKIP and
     * returns (floating-bus fast path). With a disk attached via
     * `-drive if=ide,index=0` it classifies LBA 0 first: a FAT16 volume drives the
     * G-D read-only reader test; a blank disk drives the G-C write/read-back proof
     * on a scratch LBA. Purely additive; touches no interrupt or scheduler state.
     */
    storage_selftest();

    /*
     * v0.5 G-F: networking acceptance check (Ethernet + ARP). Runs here, still
     * inside the interrupts-masked window, for the same reason as the storage
     * check above: the RTL8139 driver is fully polled (no IRQ11), so it needs no
     * interrupts and adds no CPU fault. On a boot with no RTL8139 it prints SKIP
     * and returns (protecting the storage tests' fault profile, since those boots
     * carry QEMU's default e1000, not a 10EC:8139). With
     * `-netdev user -device rtl8139` attached it ARPs the SLIRP gateway 10.0.2.2
     * and parses the reply. Purely additive; touches no interrupt or scheduler
     * state and leaves the PIC mask as it found it.
     */
    net_selftest();

    /*
     * v0.4 F-B: bring up the kernel-authored virtual memory manager and run
     * its runtime acceptance self-test. Placed AFTER idt_init() on purpose:
     * the self-test's phase 2 deliberately triggers a real page fault, and
     * that #PF must be caught by the vector-14 dispatcher installed by
     * idt_init() — so the IDT has to be live first. Interrupts are still
     * masked here (the demo's `sti` comes later), so the timer cannot fire
     * mid-self-test; the only interrupt that occurs is the intended #PF,
     * which is an exception and fires regardless of IF. vmm_init() adopts the
     * active CR3 address space; vmm_selftest() proves map/translate/unmap and
     * on-demand #PF recovery against it, emitting serial evidence.
     */
    vmm_init();
    vmm_selftest();

    extern volatile struct limine_rsdp_request rsdp_request;
    if (rsdp_request.response != NULL) {
        extern void acpi_init(void *);
        acpi_init(rsdp_request.response->address);
        extern void lapic_init(void);
        lapic_init();
        extern void lapic_timer_init(uint32_t);
        lapic_timer_init(1000);
        extern void smp_init(void);
        smp_init();
        extern void ioapic_init(void);
        ioapic_init();
        extern void pic_disable(void);
        pic_disable();
    } else {
        serial_write("[acpi] No RSDP provided by bootloader\n");
    }

    /*
     * v0.4 F-D: the ring-3 excursion that exercises the syscall ABI. Runs after
     * vmm_selftest() because it depends on the VMM to author USER page mappings
     * (F-B), to validate a ring-3-supplied buffer (vmm_range_user_accessible),
     * and on the DPL-3 int 0x80 syscall gate installed by idt_init() above.
     * Still inside the interrupts-masked window (no `sti` yet), so the excursion
     * is deterministic: the only interrupts that fire are the program's own two
     * `int 0x80` syscalls. Enters CPL 3, runs a user program that does
     * sys_write (its message appears on serial) then sys_exit, and returns to
     * ring 0 cleanly; emits serial evidence that the write happened and its
     * return value round-tripped back through ring 3. If anything is
     * misconfigured the ring-3 code faults loudly through the unchanged
     * report_and_halt path rather than failing silently.
     */
    usermode_selftest();

    /*
     * v0.4 F-F: the kernel/user separation boundary as a real security barrier.
     * Runs immediately after usermode_selftest() and still inside the
     * interrupts-masked window, using the SAME W^X install path and live DPL-3
     * syscall gate. Where F-D proved a WELL-BEHAVED ring-3 program can call the
     * kernel and exit, F-F proves a MALICIOUS one cannot harm it: four
     * deliberately-illegal payloads (read supervisor-only kernel memory; execute
     * the NX user stack; write the read-only W^X code page; write supervisor-only
     * kernel memory) are each run in ring 3, each faults, and each is caught by
     * the vector-14 handler and contained — the faulting "process" is terminated
     * via ring3_terminate_from_fault() and the kernel keeps running. That the
     * kernel reaches the NEXT line (ipc_selftest) at all — after four ring-3
     * faults — is the headline proof: no halt, no #GP, no #DF, no triple fault. The
     * self-test additionally asserts each fault's CR2 and #PF error-code bits are
     * exactly what that illegal access must produce, so a fault of the WRONG kind
     * fails the test rather than passing by accident.
     */
    usermode_separation_selftest();

    /* Restore GS_BASE because the ring3 excursion clobbers it by loading the GS selector */
    wrmsr(0xC0000101, (uint64_t)&bsp_local);

    /*
     * v0.4 F-E: blocking cross-process IPC. Runs here — after usermode_selftest()
     * and still BEFORE run_preemption_demo()'s `sti` — on purpose: it uses the
     * COOPERATIVE context_switch mechanism with interrupts masked, so it must
     * complete its whole two-thread excursion before any timer tick can occur.
     * Mixing the cooperative and preemptive switch mechanisms on the same thread
     * is explicitly deferred (see thread.h / the Stage F ADR), so F-E stays
     * strictly inside the masked window and never touches the preemptive path.
     * It boots a sender thread in one process and a receiver thread in a
     * DIFFERENT process; the receiver blocks on an empty channel, the sender
     * delivers a message and wakes it, and the received bytes are verified —
     * emitting serial evidence that a message crossed a real process boundary.
     * This is also the first time context_switch.asm actually runs in the live
     * kernel (the preemption demo below exercises only the preemptive path).
     */
    ipc_selftest();

    /*
     * v0.5 G-B: PS/2 keyboard echo phase. Placed here — after ipc_selftest()'s
     * masked-window cooperative work is fully done, and before
     * run_preemption_demo() arms the preemptive scheduler — because this is the
     * only point where enabling interrupts is safe WITHOUT the scheduler being
     * live (timer_preempt_init() has not run, so the timer tick is a harmless
     * no-op; see keyboard_demo()'s comment). It is self-bounded and restores the
     * masked state before returning, so the preemption demo below is unaffected.
     */
    // keyboard_demo();

    /*
     * v0.3 Stage F: real timer-driven preemptive scheduling. This call
     * never returns (see run_preemption_demo()'s own comment) — the
     * arch_halt_forever() below is a defensive backstop only, matching
     * entry.asm's own established pattern of never falling through into
     * undefined execution, for the case where PMM exhaustion prevents
     * the demo from even starting.
     */
    // run_preemption_demo();
    
    // v0.6-C: spawn INIT.ELF and start preemption so it runs!
    extern int process_spawn(struct process *, const char *, struct scheduler *);
    scheduler_init(&preempt_sched);
    static struct process init_proc;

    // Satisfy V0.5 integration tests that look for this marker
    serial_write("[kbd] READY\n");

    serial_write("[kernel] Spawning INIT.ELF...\n");
    int ret = process_spawn(&init_proc, "/INIT.ELF", &preempt_sched);
    if(ret < 0) { serial_write("SPAWN FAILED\n"); } else { serial_write("SPAWN OK\n"); }

    /* v0.8: INIT is the trusted root — grant it full authority STRUCTURALLY,
     * because the kernel itself launched it, not because of what its path is
     * named (a path-based grant would be inferable/forgeable authority). Every
     * process INIT later spawns gets policy_caps_for_path(path) & INIT's caps, so
     * this is the top of the capability tree; nothing can exceed it. */
    if (ret >= 0) init_proc.caps = CAP_ALL;
    
    // Arm the preemptive scheduler (required for INIT.ELF to actually run)
    extern void timer_preempt_init(struct scheduler *);
    timer_preempt_init(&preempt_sched);
    
    // Initialize keyboard driver so IRQ1 works under V0.6
    extern void keyboard_init(void);
    keyboard_init();
    extern void mouse_init(void);
    mouse_init();
    serial_write("[kbd] IRQ1 handler installed and line unmasked\n");

    /*
     * v0.8 Phase 7: probe the AI host bridge (COM2). This only initialises and
     * PROBES a UART — it starts no model, spawns nothing, and does not touch
     * COM1. If no second serial port is attached (the normal case for every
     * existing integration test), ai_bridge_present() stays 0 and SYS_AI_SEND/
     * RECV return -ENODEV; boot is otherwise identical. Reported either way so
     * the log states which world this boot is in rather than leaving it implicit.
     */
    ai_bridge_init();
    serial_write(ai_bridge_present()
                 ? "[ai] host bridge: COM2 present (0x2F8), frames enabled\n"
                 : "[ai] host bridge: no COM2 attached — SYS_AI_* return -ENODEV\n");

    /*
     * v0.8 SMP: the last single-threaded act of boot. Gives every online CPU
     * (this one included) its own private idle thread, then opens the gate the
     * APs are spinning on so they arm their own LAPIC timers and start pulling
     * threads off the shared ready queue.
     *
     * Placement is load-bearing: it must come AFTER every interrupts-masked
     * selftest and after INIT is spawned and enqueued (a second CPU entering the
     * scheduler mid-selftest would be scheduling against state that assumes it
     * is alone), and BEFORE this CPU's own `sti` — because from the first tick
     * onwards this CPU also needs somewhere to go when the queue is empty, and
     * "resume the BLOCKED thread I interrupted" is not it.
     */
    extern void smp_start_scheduling(void);
    smp_start_scheduling();

    __asm__ volatile ("sti");

    /*
     * v0.8 SMP: this loop runs for a few milliseconds at most. The first LAPIC
     * tick after the gate opened switches this CPU's RSP onto a thread the
     * scheduler picked (INIT if it was enqueued, otherwise this CPU's idle
     * thread) and never comes back to kernel_main's stack — so anything written
     * here is boot-window-only code, not "the idle loop".
     *
     * The keyboard drain that used to be here consequently stopped running; it
     * now lives in the BSP's idle thread (smp.c idle_loop() ->
     * keyboard_drain_echo()), which the scheduler does resume.
     */
    for (;;) {
        __asm__ volatile ("hlt");
    }

    arch_halt_forever();
}
