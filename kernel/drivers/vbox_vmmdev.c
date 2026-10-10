/*
 * kernel/drivers/vbox_vmmdev.c — VMMDev mechanism (the privileged half).
 *
 * Locates the VMMDev control device (PCI 80EE:CAFE), allocates a contiguous
 * <4 GiB request buffer, and sends VMMDEVREQ_SET_MOUSE_STATUS with
 * VMMDEV_MOUSE_GUEST_CAN_ABSOLUTE. That single handshake is what flips the host
 * from relative capture to absolute pointing and makes it composite the
 * hardware cursor (the sprite vbox_hgsmi.c already uploaded) at the true
 * pointer position — Kali's smooth, single, correctly-tracking cursor.
 *
 * All wire-format arithmetic (struct layout, the fill helper) is the host-tested
 * pure logic in vbox_vmmdev.h; this file only does PCI probing, the DMA buffer,
 * and the port write. VMMDev is present under both VBoxVGA and VMSVGA, so unlike
 * HGSMI this does not depend on the graphics controller — but it is still a
 * VirtualBox device, so under plain QEMU the probe finds nothing and we no-op.
 */

#include "vbox_vmmdev.h"
#include "pci.h"
#include "serial.h"
#include "../include/spinlock.h"
#include "../arch/x86_64/cpu/io.h"
#include "../mm/pmm.h"

/* Set once the host confirms it wants absolute pointing (i.e. it draws the
 * hardware cursor). Read by userspace via SYS_HOST_CURSOR. 0 under QEMU / any
 * host that never accepted the handshake, so the SW cursor stays the fallback. */
int g_vmmdev_host_cursor = 0;

int vbox_vmmdev_host_cursor_active(void) { return g_vmmdev_host_cursor; }

/* Host's preferred screen size, filled by the display-change query in init.
 * 0,0 means "host told us nothing" — the autofit path then leaves Limine's
 * boot framebuffer mode untouched (fail-safe). */
static uint32_t g_want_w = 0, g_want_h = 0;

/* The request buffer is shared by init, mouse polling, and display polling.
 * Runtime users serialize access; readiness stays false until init stops using
 * the buffer so an early timer tick cannot overlap the handshake. */
static uint16_t g_io_base  = 0;
static uint32_t g_req_phys = 0;
static void    *g_req_virt = 0;
static volatile int g_vmmdev_ready = 0;
static spinlock_t g_vmmdev_request_lock = SPINLOCK_INIT;

/* Refresh host cursor ownership and read its current absolute position
 * (0..0xFFFF per axis). Returns 1 and fills *x,*y when absolute pointing is
 * active; 0 otherwise. */
int vbox_vmmdev_read_abs(int32_t *x, int32_t *y)
{
    if (!g_vmmdev_ready || !g_req_virt || !g_io_base) return 0;
    uint64_t flags = spin_lock_irqsave(&g_vmmdev_request_lock);
    struct vmmdev_mouse_status *m = (struct vmmdev_mouse_status *)g_req_virt;
    vmmdev_init_mouse_status(m, VMMDEVREQ_GET_MOUSE_STATUS, 0);
    __asm__ volatile ("mfence" ::: "memory");
    outl(g_io_base + VMMDEV_PORT_OFF_REQUEST, g_req_phys);
    __asm__ volatile ("mfence" ::: "memory");
    int result = m->header.rc < 0 ? 0 : 1;
    if (result) {
        int host_wants_absolute =
            (m->mouse_features & VMMDEV_MOUSE_HOST_WANTS_ABSOLUTE) != 0;
        if (host_wants_absolute != g_vmmdev_host_cursor) {
            g_vmmdev_host_cursor = host_wants_absolute;
            serial_write(host_wants_absolute
                         ? "[vmmdev] host absolute pointer active\n"
                         : "[vmmdev] host absolute pointer inactive\n");
        }
        if (host_wants_absolute) {
            if (x) *x = m->pointer_pos_x;
            if (y) *y = m->pointer_pos_y;
        } else {
            result = 0;
        }
    }
    spin_unlock_irqrestore(&g_vmmdev_request_lock, flags);
    return result;
}

int vbox_vmmdev_wanted_display(uint32_t *w, uint32_t *h)
{
    if (!g_want_w || !g_want_h) return 0;
    if (w) *w = g_want_w;
    if (h) *h = g_want_h;
    return 1;
}

int vbox_vmmdev_poll_display(uint32_t *w, uint32_t *h)
{
    if (!g_req_virt || !g_io_base) return 0;

    uint64_t flags = spin_lock_irqsave(&g_vmmdev_request_lock);
    struct vmmdev_display_change_request2 *d =
        (struct vmmdev_display_change_request2 *)g_req_virt;
    vmmdev_init_display_change(d, VMMDEV_EVENT_DISPLAY_CHANGE_REQUEST);
    __asm__ volatile ("mfence" ::: "memory");
    outl(g_io_base + VMMDEV_PORT_OFF_REQUEST, g_req_phys);
    __asm__ volatile ("mfence" ::: "memory");

    if (d->header.rc < 0) {
        spin_unlock_irqrestore(&g_vmmdev_request_lock, flags);
        return -1;
    }
    if (!d->xres || !d->yres) {
        spin_unlock_irqrestore(&g_vmmdev_request_lock, flags);
        return 0;
    }

    g_want_w = d->xres;
    g_want_h = d->yres;
    if (w) *w = g_want_w;
    if (h) *h = g_want_h;
    spin_unlock_irqrestore(&g_vmmdev_request_lock, flags);
    return 1;
}

/* Brief TSC spin (~2-3 ms) between display-size polls: the host may post the
 * window size a tick after we report graphics support. No SSE; pause-hinted. */
static inline uint64_t vmm_rdtsc(void)
{
    uint32_t a, d;
    __asm__ volatile ("rdtsc" : "=a"(a), "=d"(d));
    return ((uint64_t)d << 32) | a;
}
static void vmm_spin_brief(void)
{
    uint64_t t0 = vmm_rdtsc();
    while (vmm_rdtsc() - t0 < 6000000ULL)
        __asm__ volatile ("pause");
}

void vbox_vmmdev_init(void)
{
    struct pci_device dev;
    if (!pci_find_device(VBOX_VMMDEV_VENDOR, VBOX_VMMDEV_DEVICE, &dev)) {
        serial_write("[vmmdev] VMMDev (80EE:CAFE) not present - absolute mouse skipped\n");
        return;
    }
    if (!pci_bar_is_io(dev.bar[0])) {
        serial_write("[vmmdev] BAR0 is not an I/O region - abort\n");
        return;
    }

    /* VMMDev speaks the request protocol over port I/O; enable I/O space +
     * bus master (the host reads the request buffer out of guest RAM). */
    pci_enable_bus_master_io(&dev);
    uint16_t io_base = pci_bar_io_base(dev.bar[0]);
    serial_write("[vmmdev] found; req port=");
    serial_write_hex64(io_base);
    serial_write("\n");

    /* One contiguous <4 GiB page for the request; the host is handed its 32-bit
     * physical address, so it must be page-aligned and below 4 GiB (the PMM
     * only tracks <4 GiB, so a contiguous alloc satisfies both). */
    void *phys = physical_pages_alloc_contiguous(1);
    if (!phys) {
        serial_write("[vmmdev] request buffer alloc failed - abort\n");
        return;
    }
    uint32_t req_phys = (uint32_t)(uintptr_t)phys;
    void *req_virt = pmm_phys_to_virt((uint64_t)(uintptr_t)phys);

    /* Persist for the mouse IRQ's on-demand absolute-position reads. */
    g_io_base  = io_base;
    g_req_phys = req_phys;
    g_req_virt = req_virt;

    /* UNLOCK THE HOST FIRST. VBox's VMMDev dispatcher rejects every non-exempt
     * request with VERR_NOT_SUPPORTED (-37) until the guest reports its info
     * (which sets fu32AdditionsOk host-side). Without this, SET_MOUSE_STATUS
     * below comes back -37 and the host never switches to absolute pointing. */
    struct vmmdev_guest_info *g = (struct vmmdev_guest_info *)req_virt;
    vmmdev_init_guest_info(g);
    __asm__ volatile ("mfence" ::: "memory");
    outl(io_base + VMMDEV_PORT_OFF_REQUEST, req_phys);
    __asm__ volatile ("mfence" ::: "memory");
    serial_write("[vmmdev] REPORT_GUEST_INFO rc=");
    serial_write_dec64((uint64_t)(uint32_t)g->header.rc);
    serial_write("\n");
    if (g->header.rc < 0) {
        serial_write("[vmmdev] host rejected guest info - absolute mouse unavailable\n");
        return;
    }

    struct vmmdev_mouse_status *m = (struct vmmdev_mouse_status *)req_virt;

    /* Ask the host for absolute pointing (+ new protocol so it may also signal
     * position via VMMDev events). This is the piece that makes the host draw
     * the cursor. */
    vmmdev_init_mouse_status(m, VMMDEVREQ_SET_MOUSE_STATUS,
                             VMMDEV_MOUSE_GUEST_CAN_ABSOLUTE | VMMDEV_MOUSE_NEW_PROTOCOL);
    __asm__ volatile ("mfence" ::: "memory"); /* stores visible before submit */
    outl(io_base + VMMDEV_PORT_OFF_REQUEST, req_phys);
    __asm__ volatile ("mfence" ::: "memory"); /* host wrote rc back */
    serial_write("[vmmdev] SET_MOUSE_STATUS rc=");
    serial_write_dec64((uint64_t)(uint32_t)m->header.rc);
    serial_write("\n");

    /* Proof the handshake took: after accepting absolute, the host echoes
     * HOST_WANTS_ABSOLUTE back in a GET_MOUSE_STATUS reply. */
    vmmdev_init_mouse_status(m, VMMDEVREQ_GET_MOUSE_STATUS, 0);
    __asm__ volatile ("mfence" ::: "memory");
    outl(io_base + VMMDEV_PORT_OFF_REQUEST, req_phys);
    __asm__ volatile ("mfence" ::: "memory");
    serial_write("[vmmdev] GET_MOUSE_STATUS rc=");
    serial_write_dec64((uint64_t)(uint32_t)m->header.rc);
    serial_write(" features=");
    serial_write_hex64(m->mouse_features);
    if (m->mouse_features & VMMDEV_MOUSE_HOST_WANTS_ABSOLUTE) {
        /* Host confirmed it is compositing the hardware cursor at the true
         * pointer position. Tell userspace (via SYS_HOST_CURSOR) to stop
         * drawing its own software arrow, so there is exactly one cursor. */
        g_vmmdev_host_cursor = 1;
        serial_write(" -> host now wants ABSOLUTE (hardware cursor active)\n");
    } else {
        serial_write(" -> host did NOT switch to absolute\n");
    }

    /* Tell the host the guest handles dynamic graphics. THIS is what makes VBox
     * start posting the window size via GetDisplayChangeRequest; without it the
     * request comes back empty ("wants 0x0") and the desktop stays at Limine's
     * 1024x768 inside a larger window (and the cursor scales against the wrong
     * size, so clicks drift). Reuses the same buffer/port. */
    struct vmmdev_mask *cap = (struct vmmdev_mask *)req_virt;
    vmmdev_init_mask(cap, VMMDEVREQ_SET_GUEST_CAPABILITIES,
                     VMMDEV_GUEST_SUPPORTS_GRAPHICS, 0);
    __asm__ volatile ("mfence" ::: "memory");
    outl(io_base + VMMDEV_PORT_OFF_REQUEST, req_phys);
    __asm__ volatile ("mfence" ::: "memory");
    serial_write("[vmmdev] SET_GUEST_CAPABILITIES(GRAPHICS) rc=");
    serial_write_dec64((uint64_t)(uint32_t)cap->header.rc);
    serial_write("\n");

    /* Ask the host what screen size it wants (the VirtualBox window size) — the
     * input to the auto-fit mode-set (vbox_display_autofit). event_ack latches
     * the pending request. The host may post the size a tick AFTER the capability
     * report, so poll briefly rather than giving up on a single empty reply. */
    struct vmmdev_display_change_request2 *d =
        (struct vmmdev_display_change_request2 *)req_virt;
    for (int attempt = 0; attempt < 32; attempt++) {
        vmmdev_init_display_change(d, VMMDEV_EVENT_DISPLAY_CHANGE_REQUEST);
        __asm__ volatile ("mfence" ::: "memory");
        outl(io_base + VMMDEV_PORT_OFF_REQUEST, req_phys);
        __asm__ volatile ("mfence" ::: "memory");
        if (d->header.rc >= 0 && d->xres && d->yres)
            break;
        vmm_spin_brief();
    }
    serial_write("[vmmdev] GET_DISPLAY_CHANGE rc=");
    serial_write_dec64((uint64_t)(uint32_t)d->header.rc);
    serial_write(" wants ");
    serial_write_dec64(d->xres);
    serial_write("x");
    serial_write_dec64(d->yres);
    serial_write(" bpp ");
    serial_write_dec64(d->bpp);
    serial_write("\n");
    if (d->header.rc >= 0 && d->xres && d->yres) {
        g_want_w = d->xres;
        g_want_h = d->yres;
    }
    g_vmmdev_ready = 1;
}
