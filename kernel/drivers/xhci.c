/*
 * kernel/drivers/xhci.c — xHCI controller mechanism (QEMU/VirtualBox-proven).
 *
 * The privileged half of the USB HID driver: real MMIO against the controller's
 * BAR, real DMA rings (command / event / transfer) in <4 GiB contiguous memory,
 * the reset-and-run bring-up sequence (xHCI spec 4.2), USB device enumeration
 * over control transfers, and HID boot-report draining into the gui_event ring.
 * Every bitfield it relies on is the host-tested pure logic in xhci.h; this file
 * only issues the MMIO and DMA. Proven in QEMU/VirtualBox by injected key/pointer
 * events reaching the desktop — nothing here is simulated.
 *
 * Design (ADR-0019): the controller fills its event ring by DMA regardless of
 * interrupts, so steady-state HID reports are drained by POLLING the event ring
 * (cycle bit) from the BSP timer tick — no xHCI interrupt is wired into the IDT.
 * Enumeration runs once at init in the interrupts-masked boot window, busy-polling
 * the event ring directly. Single controller, HID boot protocol, no hubs, no
 * hot-unplug (declared ceilings).
 */

#include "xhci.h"
#include "pci.h"
#include "serial.h"
#include "keyboard.h"
#include "../arch/x86_64/cpu/io.h"
#include "../mm/pmm.h"
#include "../arch/x86_64/mm/vmm.h"

extern void push_gui_event(uint32_t type, uint32_t d1, uint32_t d2, uint32_t d3);
extern uint64_t *vmm_get_active_pml4_virt(void);
extern int vmm_map(uint64_t *, uint64_t, uint64_t, uint64_t);

/* Fresh higher-half VA for the xHCI BAR, distinct from IOAPIC's 0xFFFFC00000001000.
 * The BAR is multiple 4 KiB pages; we map a fixed window and loop. */
#define XHCI_VIRT_BASE 0xFFFFC00000010000ULL
#define XHCI_BAR_PAGES 16u          /* 64 KiB window — qemu-xhci BAR0 is 16 KiB */

#define TRBS_PER_RING  256u         /* one 4 KiB page / 16-byte TRB             */
#define XHCI_MAX_HID   8u           /* enumerated HID devices (no hubs, few ports) */

struct xhci_ring {
    struct xhci_trb *trb;           /* CPU (HHDM) pointer to the ring           */
    uint32_t phys;                  /* physical base (programmed into HW)       */
    uint32_t enqueue;               /* producer index (command/transfer rings)  */
    uint32_t dequeue;               /* consumer index (event ring)              */
    uint32_t cycle;                 /* current cycle-bit state                  */
};

/* One enumerated HID boot device: its slot, its interrupt-IN endpoint (DCI +
 * max packet size) and that endpoint's transfer ring + report DMA buffer.
 * prev[] holds the last keyboard report for press/release diffing (Phase B3). */
struct xhci_hid {
    int present;
    uint8_t slot_id;
    uint8_t proto;                  /* 1 = keyboard, 2 = mouse                  */
    uint8_t ep_dci;                 /* DCI of the interrupt-IN endpoint         */
    uint16_t ep_mps;
    struct xhci_ring ep0;           /* EP0 control transfer ring                */
    struct xhci_ring epin;          /* interrupt-IN transfer ring               */
    uint32_t *in_ctx;               /* input context (CPU ptr)                  */
    uint32_t in_ctx_phys;
    uint8_t  *dev_ctx;              /* output device context (CPU ptr)          */
    uint32_t dev_ctx_phys;
    uint8_t  *report;               /* interrupt-IN report DMA buffer           */
    uint32_t report_phys;
    uint8_t  prev[8];               /* previous boot-keyboard report (B3 diff)  */
};

struct xhci {
    volatile uint8_t *cap;          /* BAR0 virtual base (capability regs)      */
    volatile uint8_t *op;           /* operational regs = cap + CAPLENGTH       */
    volatile uint8_t *rt;           /* runtime regs = cap + RTSOFF              */
    volatile uint8_t *db;           /* doorbell array = cap + DBOFF             */
    uint32_t max_slots;
    uint32_t max_ports;
    uint32_t ctx_size;              /* 32 or 64 bytes                           */
    uint64_t *dcbaa;                /* device context base addr array (CPU ptr) */
    struct xhci_ring cmd;           /* command ring                             */
    struct xhci_ring evt;           /* event ring                               */
    struct xhci_hid hid[XHCI_MAX_HID];
    uint32_t hid_count;
    int running;
};

static struct xhci g_xhci;

/* ---- MMIO register access -------------------------------------------------*/
static inline uint32_t r32(volatile uint8_t *b, uint32_t off) { return *(volatile uint32_t *)(b + off); }
static inline void     w32(volatile uint8_t *b, uint32_t off, uint32_t v) { *(volatile uint32_t *)(b + off) = v; }
/* 64-bit xHCI regs are two contiguous dwords; every structure we program is
 * <4 GiB (PMM ceiling, ADR-0008) so the high dword is always 0. Lo then hi. */
static inline void w64(volatile uint8_t *b, uint32_t off, uint64_t v)
{
    *(volatile uint32_t *)(b + off)     = (uint32_t)v;
    *(volatile uint32_t *)(b + off + 4) = (uint32_t)(v >> 32);
}

static void mzero(void *p, uint32_t n) { volatile uint8_t *d = p; while (n--) *d++ = 0; }

/* Map the (multi-page) BAR window UC and return the CPU pointer to its base. */
static volatile uint8_t *xhci_map_bar(uint64_t phys)
{
    uint64_t page = phys & ~0xFFFULL;
    for (uint32_t i = 0; i < XHCI_BAR_PAGES; i++) {
        if (!vmm_map(vmm_get_active_pml4_virt(), XHCI_VIRT_BASE + i * 0x1000ULL,
                     page + i * 0x1000ULL, VMM_PRESENT | VMM_WRITE | VMM_PCD | VMM_PWT))
            return 0;
    }
    return (volatile uint8_t *)(XHCI_VIRT_BASE + (phys & 0xFFFULL));
}

/* Contiguous <4 GiB DMA block, zeroed; returns CPU ptr and sets *phys_out. */
static void *dma_alloc(uint32_t pages, uint32_t *phys_out)
{
    void *phys = physical_pages_alloc_contiguous(pages);
    if (!phys) return 0;
    *phys_out = (uint32_t)(uintptr_t)phys;
    void *v = pmm_phys_to_virt((uint64_t)(uintptr_t)phys);
    mzero(v, pages * 4096u);
    return v;
}

static int ring_init(struct xhci_ring *r)
{
    r->trb = dma_alloc(1, &r->phys);
    if (!r->trb) return -1;
    r->enqueue = r->dequeue = 0;
    r->cycle = 1;
    return 0;
}

/* Terminate a producer ring (command/transfer) with a Link TRB back to base,
 * Toggle-Cycle set — the event ring uses the ERST instead and gets no Link. */
static void ring_set_link(struct xhci_ring *r)
{
    struct xhci_trb *link = &r->trb[TRBS_PER_RING - 1];
    link->param_lo = r->phys;
    link->param_hi = 0;
    link->status = 0;
    link->control = xhci_trb_ctrl(XHCI_TRB_LINK, XHCI_TRB_TC, r->cycle);
}

/* ==== Phase B2 — command/event ring engine + USB enumeration ================
 * All of this runs once at init in the interrupts-masked boot window, so it
 * busy-polls the event ring directly (no IRQ). Every completion below is a real
 * controller response — nothing is assumed to have succeeded. */

#define XHCI_SPIN 2000000u

/* Doorbell write: slot 0, target 0 = command ring; a device slot's doorbell
 * target is the endpoint DCI (EP0 = 1). */
static inline void ring_doorbell(uint32_t slot, uint32_t target)
{
    w32(g_xhci.db, slot * 4u, target);
}

/* Push one TRB onto a producer ring (command/transfer) at its enqueue index,
 * stamped with the ring's current cycle, then advance. When enqueue wraps past
 * the Link TRB we restamp that Link with the cycle of the lap just written so
 * the controller follows it (its TC then toggles the controller's cycle).
 * ponytail: single 256-TRB segment per ring; a multi-segment ring would need an
 * ERST-style table — out of scope (boot HID, one device, no hubs). */
static void ring_push(struct xhci_ring *r, uint32_t p_lo, uint32_t p_hi,
                      uint32_t status, uint32_t type, uint32_t flags)
{
    uint32_t used = r->cycle;
    struct xhci_trb *t = &r->trb[r->enqueue];
    t->param_lo = p_lo;
    t->param_hi = p_hi;
    t->status   = status;
    t->control  = xhci_trb_ctrl(type, flags, used);
    uint32_t prev = r->enqueue;
    r->enqueue = xhci_ring_advance(r->enqueue, TRBS_PER_RING, &r->cycle);
    if (r->enqueue == 0 && prev != 0) {     /* wrapped: refresh Link cycle */
        struct xhci_trb *link = &r->trb[TRBS_PER_RING - 1];
        link->param_lo = r->phys;
        link->param_hi = 0;
        link->status   = 0;
        link->control  = xhci_trb_ctrl(XHCI_TRB_LINK, XHCI_TRB_TC, used);
    }
}

/* Busy-poll the event ring for the next event whose type == want; copy it out.
 * Non-matching events (e.g. an interleaved port-status change) are consumed and
 * skipped. Returns 0 on timeout. Advances ERDP (with EHB) as it drains. */
static int evt_wait(uint32_t want, struct xhci_trb *out, uint32_t spins)
{
    for (uint32_t i = 0; i < spins; i++) {
        struct xhci_trb *e = &g_xhci.evt.trb[g_xhci.evt.dequeue];
        if ((e->control & XHCI_TRB_CYCLE) != g_xhci.evt.cycle)
            continue;                       /* no new event yet */
        struct xhci_trb ev = *e;            /* copy before releasing the slot */
        g_xhci.evt.dequeue++;
        if (g_xhci.evt.dequeue >= TRBS_PER_RING) {
            g_xhci.evt.dequeue = 0;
            g_xhci.evt.cycle ^= 1u;
        }
        w64(g_xhci.rt, XHCI_RT_IR0 + XHCI_IR_ERDP,
            (uint64_t)(g_xhci.evt.phys + g_xhci.evt.dequeue * 16u) | XHCI_ERDP_EHB);
        if (xhci_trb_type(&ev) == want) { *out = ev; return 1; }
    }
    return 0;
}

/* Issue a command TRB, ring host doorbell 0, wait for its Command Completion.
 * Returns the completion code (XHCI_CC_SUCCESS on success); *slot_out (if given)
 * gets the event's slot id (meaningful for Enable Slot). */
static uint32_t cmd_exec(uint32_t p_lo, uint32_t p_hi, uint32_t type,
                         uint32_t flags, uint8_t *slot_out)
{
    ring_push(&g_xhci.cmd, p_lo, p_hi, 0, type, flags);
    ring_doorbell(XHCI_DB_HOST, 0);
    struct xhci_trb ev;
    if (!evt_wait(XHCI_TRB_CMD_COMPL_EVT, &ev, XHCI_SPIN)) return 0xFFu;
    if (slot_out) *slot_out = (uint8_t)xhci_evt_slot_id(&ev);
    return xhci_evt_completion_code(&ev);
}

/* ---- USB EP0 control transfer + port reset --------------------------------*/

/* Port Speed lives in PORTSC bits [13:10]. Default xHCI PSI: 1=Full 2=Low
 * 3=High 4=SuperSpeed. */
#define XHCI_PORTSC_SPEED(p) (((p) >> 10) & 0xFu)

/* Default EP0 max packet size by speed (corrected from bMaxPacketSize0 for
 * FS/LS after the first descriptor read). */
static uint32_t ep0_mps_for_speed(uint32_t sp)
{
    if (sp == 4) return 512u;   /* SuperSpeed */
    if (sp == 3) return 64u;    /* High       */
    return 8u;                  /* Full/Low   */
}

/* Busy-wait `ms` milliseconds off PIT channel 2 — the one PIT channel the
 * system tick (channel 0) does not use, so the scheduler clock is untouched.
 * A full-speed device needs the USB 2.0 recovery intervals after port reset
 * (TRSTRCY ~10ms) and after SET_ADDRESS (2ms, §9.2.6.3) before it will answer
 * EP0. QEMU's HID enumerates at high speed and its model ignores those delays,
 * but VirtualBox's xHCI enumerates the same devices at FULL speed and enforces
 * them — without the wait the first GET_DESCRIPTOR after Address Device returns
 * a USB Transaction Error (cc=4). Real hardware needs these delays too; this is
 * not a VBox workaround. Runs only in the masked boot window.
 * ponytail: PIT ch2 one-shot polled busy-wait; fine for a handful of boot-time
 * waits, not for anything on the steady-state path. */
static void xhci_delay_ms(uint32_t ms)
{
    while (ms--) {
        uint16_t count = 1193u;                     /* ~1ms at 1.193182 MHz */
        uint8_t g = inb(0x61) & 0xFCu;              /* speaker off, gate off  */
        outb(0x61, g);
        outb(0x43, 0xB0u);                          /* ch2, lo/hi, mode0, bin */
        outb(0x42, (uint8_t)(count & 0xFF));
        outb(0x42, (uint8_t)(count >> 8));
        outb(0x61, (uint8_t)(g | 0x01u));           /* gate high -> count down */
        while (!(inb(0x61) & 0x20u)) { }            /* OUT2 high == count == 0 */
        outb(0x61, g);                              /* gate low               */
    }
}

/* Reset a 1-based root-hub port that reports a connection; return 1 if it comes
 * up Enabled. Read-modify-write PORTSC without re-asserting the RW1C change bits
 * and without writing PED=1 (which would DISABLE the port) — xHCI 4.19/5.4.8. */
static int port_reset(uint32_t port)
{
    uint32_t off = XHCI_OP_PORTSC_BASE + (port - 1u) * XHCI_PORT_REG_SIZE;
    uint32_t p = r32(g_xhci.op, off);
    if (!(p & XHCI_PORTSC_CCS)) return 0;
    uint32_t base = p & ~XHCI_PORTSC_RW1C_MASK & ~XHCI_PORTSC_PED;
    w32(g_xhci.op, off, base | XHCI_PORTSC_PR);
    for (uint32_t i = 0; i < XHCI_SPIN; i++)
        if (r32(g_xhci.op, off) & XHCI_PORTSC_PRC) break;
    p = r32(g_xhci.op, off);
    /* Clear PRC + CSC (write-1-to-clear), keep everything else stable. */
    w32(g_xhci.op, off, (p & ~XHCI_PORTSC_RW1C_MASK & ~XHCI_PORTSC_PED)
                        | XHCI_PORTSC_PRC | XHCI_PORTSC_CSC);
    return (r32(g_xhci.op, off) & XHCI_PORTSC_PED) ? 1 : 0;
}

/* One EP0 control transfer: Setup [+ Data-IN] + Status, IDT setup, IOC on the
 * status stage so exactly one Transfer Event lands. Handles IN-data reads and
 * no-data OUT requests (SET_CONFIGURATION / SET_PROTOCOL); enumeration never
 * sends OUT data. Returns 0 on success (SUCCESS or SHORT_PACKET). */
static int control_xfer(struct xhci_hid *h, uint8_t bmReqType, uint8_t bReq,
                        uint16_t wValue, uint16_t wIndex, uint16_t wLength,
                        uint32_t buf_phys)
{
    uint32_t sp_lo = (uint32_t)bmReqType | ((uint32_t)bReq << 8) | ((uint32_t)wValue << 16);
    uint32_t sp_hi = (uint32_t)wIndex | ((uint32_t)wLength << 16);
    uint32_t trt   = wLength ? (uint32_t)XHCI_TRT_IN_DATA : (uint32_t)XHCI_TRT_NO_DATA;
    ring_push(&h->ep0, sp_lo, sp_hi, 8u, XHCI_TRB_SETUP, XHCI_TRB_IDT | (trt << 16));
    if (wLength)
        ring_push(&h->ep0, buf_phys, 0, wLength, XHCI_TRB_DATA, (1u << 16)); /* DIR=IN */
    /* Status stage: direction opposite the data stage; IOC to raise an event. */
    uint32_t stflags = XHCI_TRB_IOC | (wLength ? 0u : (1u << 16));
    ring_push(&h->ep0, 0, 0, 0, XHCI_TRB_STATUS, stflags);
    ring_doorbell(h->slot_id, 1u);          /* EP0 = DCI 1 */
    struct xhci_trb ev;
    if (!evt_wait(XHCI_TRB_TRANSFER_EVT, &ev, XHCI_SPIN)) {
        serial_write("[usb-hid] ctrl xfer timeout req=");
        serial_write_dec64(bReq); serial_write("\n");
        return -1;
    }
    uint32_t cc = xhci_evt_completion_code(&ev);
    if (cc != XHCI_CC_SUCCESS && cc != XHCI_CC_SHORT_PACKET) {
        serial_write("[usb-hid] ctrl xfer fail req=");
        serial_write_dec64(bReq); serial_write(" cc=");
        serial_write_dec64(cc); serial_write("\n");
        return (int)cc;                     /* positive completion code (e.g. STALL=6) */
    }
    return 0;
}

/* Read a standard descriptor into the shared scratch, validated + retried.
 * Full-speed devices (VBox, real HW) intermittently NAK the first control
 * transfers after addressing; an attempt can complete "successfully" without
 * the DATA-stage DMA landing, leaving the shared scratch holding the PREVIOUS
 * device's descriptor — which is exactly how a keyboard on port 2 misparsed as
 * the port-1 mouse. So zero the requested length first (no stale bytes can be
 * mistaken for this device's), transfer, and require the expected
 * bDescriptorType before trusting it. QEMU (high-speed, lenient) never trips
 * this; real USB stacks retry for the same reason.
 * ponytail: fixed 4-try budget, 2ms gap — enough for FS HID; raise only if a
 * slower device ever needs it. */
static int get_desc(struct xhci_hid *h, uint16_t wValue, uint16_t wLength,
                    uint8_t *scr, uint32_t scr_phys, uint8_t want_type)
{
    for (int attempt = 0; attempt < 4; attempt++) {
        for (uint32_t z = 0; z < wLength; z++) scr[z] = 0;   /* no stale bytes */
        if (control_xfer(h, USB_DIR_IN, USB_REQ_GET_DESCRIPTOR,
                         wValue, 0, wLength, scr_phys) == 0
            && scr[1] == want_type)
            return 0;                                        /* valid read */
        xhci_delay_ms(2);
    }
    return -1;
}

/* ---- device context builders ----------------------------------------------*/
/* Input context layout: index 0 = Input Control Context, 1 = Slot Context,
 * n+1 = EP context for DCI n (each ctx_size bytes). */
static inline uint32_t *icc(struct xhci_hid *h)            { return h->in_ctx; }
static inline uint32_t *in_slot(struct xhci_hid *h)        { return (uint32_t *)((uint8_t *)h->in_ctx + g_xhci.ctx_size * 1u); }
static inline uint32_t *in_ep(struct xhci_hid *h, uint32_t dci) { return (uint32_t *)((uint8_t *)h->in_ctx + g_xhci.ctx_size * (dci + 1u)); }

/* Compute the xHCI Interval field (EP ctx dword0 [23:16]) from bInterval.
 * HS/SS: 2^(bInterval-1) microframes -> field = bInterval-1. FS/LS: bInterval
 * is in ms -> pick the field whose 2^field microframes best covers it.
 * ponytail: approximate; only sets the controller's polling rate, and we also
 * drain the event ring at timer rate, so an off-by-one interval loses nothing. */
static uint32_t ep_interval_field(uint32_t speed, uint32_t binterval)
{
    if (speed >= 3) return binterval ? binterval - 1u : 0u;
    uint32_t ms = binterval ? binterval : 1u, f = 3u;         /* 2^3 = 1ms */
    while (f < 15u && (1u << (f - 3u)) < ms) f++;
    return f;
}

/* Queue one interrupt-IN transfer on a HID endpoint's ring and ring its
 * doorbell, so the controller DMAs the next boot report into h->report and posts
 * a Transfer Event. IOC makes exactly one event land per report. */
static void hid_arm(struct xhci_hid *h)
{
    ring_push(&h->epin, h->report_phys, 0, h->ep_mps, XHCI_TRB_NORMAL, XHCI_TRB_IOC);
    ring_doorbell(h->slot_id, h->ep_dci);
}

/* Bring one connected, 1-based port to Addressed + Configured with its HID boot
 * interrupt-IN endpoint ring live. Every step waits on a real completion. */
static void enumerate_port(uint32_t port)
{
    uint32_t off = XHCI_OP_PORTSC_BASE + (port - 1u) * XHCI_PORT_REG_SIZE;
    if (!(r32(g_xhci.op, off) & XHCI_PORTSC_CCS)) return;   /* nothing attached */
    if (!port_reset(port)) return;
    xhci_delay_ms(10);                          /* TRSTRCY: reset recovery */
    uint32_t speed = XHCI_PORTSC_SPEED(r32(g_xhci.op, off));
    serial_write("[xhci] port ");
    serial_write_dec64(port);
    serial_write(" connect speed=");
    serial_write_dec64(speed);
    serial_write("\n");

    if (g_xhci.hid_count >= XHCI_MAX_HID) return;
    struct xhci_hid *h = &g_xhci.hid[g_xhci.hid_count];

    /* Enable Slot -> slot id. */
    uint8_t slot = 0;
    if (cmd_exec(0, 0, XHCI_TRB_ENABLE_SLOT, 0, &slot) != XHCI_CC_SUCCESS || !slot) {
        serial_write("[xhci] enable slot failed\n");
        return;
    }
    h->slot_id = slot;

    /* Contexts + EP0 ring; publish the output device context in the DCBAA. */
    h->in_ctx  = dma_alloc(1, &h->in_ctx_phys);
    h->dev_ctx = dma_alloc(1, &h->dev_ctx_phys);
    if (!h->in_ctx || !h->dev_ctx || ring_init(&h->ep0)) return;
    ring_set_link(&h->ep0);
    g_xhci.dcbaa[slot] = (uint64_t)h->dev_ctx_phys;

    /* Input context for Address Device: add Slot (A0) + EP0 (A1). */
    uint32_t mps = ep0_mps_for_speed(speed);
    icc(h)[0] = 0;
    icc(h)[1] = 0x3u;                                  /* A0 | A1 */
    in_slot(h)[0] = (1u << 27) | (speed << 20);        /* ctx entries=1, speed */
    in_slot(h)[1] = (port << 16);                      /* root hub port number  */
    uint32_t *ep0 = in_ep(h, 1u);
    ep0[1] = (XHCI_EPTYPE_CONTROL << 3) | (mps << 16) | (3u << 1);  /* type/mps/CErr */
    ep0[2] = h->ep0.phys | 1u;                         /* TR dequeue ptr | DCS  */
    ep0[3] = 0;
    ep0[4] = 8u;                                       /* avg TRB length        */
    if (cmd_exec(h->in_ctx_phys, 0, XHCI_TRB_ADDRESS_DEV, (uint32_t)slot << 24, 0)
        != XHCI_CC_SUCCESS) {
        serial_write("[xhci] address device failed\n");
        return;
    }
    serial_write("[xhci] slot=");
    serial_write_dec64(slot);
    serial_write(" addressed\n");
    xhci_delay_ms(10);                          /* SET_ADDRESS recovery (§9.2.6.3) */

    /* Shared enumeration scratch (one page, reused per port). */
    static uint8_t *scr; static uint32_t scr_phys;
    if (!scr) { scr = dma_alloc(1, &scr_phys); if (!scr) return; }

    /* GET_DESCRIPTOR(device, 8): read real bMaxPacketSize0 (offset 7). */
    if (get_desc(h, (uint16_t)(USB_DT_DEVICE << 8), 8u, scr, scr_phys, USB_DT_DEVICE)) return;
    uint8_t bmp0 = scr[7];
    if (speed < 3u && bmp0 && bmp0 != mps) {           /* FS/LS: fix EP0 MPS */
        icc(h)[0] = 0; icc(h)[1] = 0x2u;               /* A1 only */
        in_ep(h, 1u)[1] = (XHCI_EPTYPE_CONTROL << 3) | ((uint32_t)bmp0 << 16) | (3u << 1);
        cmd_exec(h->in_ctx_phys, 0, XHCI_TRB_EVAL_CONTEXT, (uint32_t)slot << 24, 0);
        mps = bmp0;
    }

    /* GET_DESCRIPTOR(config, 9) -> wTotalLength, then the full descriptor. */
    if (get_desc(h, (uint16_t)(USB_DT_CONFIG << 8), 9u, scr, scr_phys, USB_DT_CONFIG)) return;
    uint32_t total = (uint32_t)scr[2] | ((uint32_t)scr[3] << 8);
    if (total > 4096u) total = 4096u;                  /* scratch is one page */
    if (get_desc(h, (uint16_t)(USB_DT_CONFIG << 8), (uint16_t)total, scr, scr_phys, USB_DT_CONFIG)) return;
    uint8_t cfg_value = scr[5];                        /* bConfigurationValue */

    /* Find a HID boot interface (keyboard first, else mouse), else fall back to
     * ANY HID interface with an interrupt-IN EP — a VBox USB tablet is boot-free
     * (absolute pointer), so it only matches the ANY pass; tag it as a tablet. */
    struct usb_hid_iface hi;
    uint8_t proto = 0;
    if (usb_find_hid_boot_ep(scr, total, USB_HID_PROTO_KEYBOARD, &hi)) proto = USB_HID_PROTO_KEYBOARD;
    else if (usb_find_hid_boot_ep(scr, total, USB_HID_PROTO_MOUSE, &hi)) proto = USB_HID_PROTO_MOUSE;
    else if (usb_find_hid_boot_ep(scr, total, USB_HID_PROTO_ANY, &hi)) proto = USB_HID_PROTO_TABLET;
    if (!proto) { serial_write("[usb-hid] no HID interface on this device\n"); return; }
    h->proto  = proto;
    /* wMaxPacketSize is device-controlled (16-bit, up to 65535) but h->report is
     * a single 4096-byte DMA page; hid_arm() queues a TRB of ep_mps bytes and the
     * controller DMA-writes that many into report -> a device advertising a huge
     * mps is a kernel-memory write primitive. No real interrupt endpoint exceeds
     * 1024 (HS max), so reject anything larger as malformed/hostile (fail-closed). */
    if (hi.ep_mps == 0 || hi.ep_mps > 1024u) {
        serial_write("[usb-hid] rejecting EP: implausible wMaxPacketSize ");
        serial_write_dec64(hi.ep_mps);
        serial_write("\n");
        return;
    }
    h->ep_mps = hi.ep_mps;
    h->ep_dci = (uint8_t)xhci_dci(hi.ep_num, 1);
    serial_write("[usb-hid] iface proto=");
    serial_write(proto == USB_HID_PROTO_KEYBOARD ? "keyboard" :
                 proto == USB_HID_PROTO_MOUSE    ? "mouse" : "tablet(abs)");
    serial_write(" ep=");
    serial_write_dec64(hi.ep_addr);
    serial_write(" mps=");
    serial_write_dec64(hi.ep_mps);
    serial_write("\n");

    /* SET_CONFIGURATION, then SET_PROTOCOL(boot) on the interface. SET_PROTOCOL
     * is optional for a device whose default report layout is already the boot
     * format: VirtualBox's emulated HID STALLs it (cc=6) but still streams
     * boot-format reports, so a stall here is non-fatal — clear the halted EP0
     * and carry on. QEMU's usb-kbd/usb-mouse accept it normally.
     * The tablet is an absolute (non-boot) pointer: its DEFAULT report already
     * carries the absolute X/Y layout, so forcing boot protocol would break it —
     * skip SET_PROTOCOL entirely for the tablet.
     * ponytail: on a SET_PROTOCOL stall we trust the device's default layout is
     * boot-compatible (true for VBox and any single-report boot device); add a
     * report-descriptor parse only for a device where that fails. */
    if (control_xfer(h, 0x00, USB_REQ_SET_CONFIGURATION, cfg_value, 0, 0, 0)) return;
    if (proto != USB_HID_PROTO_TABLET) {
        int pr = control_xfer(h, 0x21, USB_HID_REQ_SET_PROTOCOL, USB_HID_BOOT_PROTOCOL,
                              hi.iface_num, 0, 0);
        if (pr == (int)XHCI_CC_STALL)
            cmd_exec(0, 0, XHCI_TRB_RESET_EP, ((uint32_t)slot << 24) | (1u << 16), 0);
        else if (pr)
            return;                         /* timeout / non-stall error is fatal */
    }

    /* Configure Endpoint: add the interrupt-IN EP with its own transfer ring. */
    if (ring_init(&h->epin)) return;
    ring_set_link(&h->epin);
    h->report = dma_alloc(1, &h->report_phys);
    if (!h->report) return;
    icc(h)[0] = 0;
    icc(h)[1] = 0x1u | (1u << h->ep_dci);              /* A0 (slot) | A(ep_dci) */
    in_slot(h)[0] = ((uint32_t)h->ep_dci << 27) | (speed << 20);  /* ctx entries */
    in_slot(h)[1] = (port << 16);
    uint32_t *epc = in_ep(h, h->ep_dci);
    epc[0] = ep_interval_field(speed, hi.ep_interval) << 16;      /* Interval */
    epc[1] = (XHCI_EPTYPE_INT_IN << 3) | ((uint32_t)h->ep_mps << 16) | (3u << 1);
    epc[2] = h->epin.phys | 1u;                        /* TR dequeue ptr | DCS  */
    epc[3] = 0;
    epc[4] = ((uint32_t)h->ep_mps << 16) | h->ep_mps;  /* MaxESIT lo | avg TRB  */
    if (cmd_exec(h->in_ctx_phys, 0, XHCI_TRB_CONFIG_EP, (uint32_t)slot << 24, 0)
        != XHCI_CC_SUCCESS) {
        serial_write("[usb-hid] configure endpoint failed\n");
        return;
    }
    serial_write("[usb-hid] configured\n");

    h->present = 1;
    g_xhci.hid_count++;
    hid_arm(h);   /* queue the first interrupt-IN transfer; xhci_poll drains it */
}

/* Scan every root-hub port once and enumerate whatever HID boot devices are
 * attached. Runs at the tail of xhci_init in the masked boot window. */
static void xhci_enumerate(void)
{
    /* USB connect debounce: a device signals connect asynchronously after the
     * root-hub ports power up, and the spec (USB 2.0 §7.1.7.3) wants ~100ms of
     * settle before a port is reset. We enumerate once here in the masked boot
     * window, so wait for the set of connected ports to stop changing before
     * the scan — otherwise a slower-attaching device (VBox presents its USB
     * keyboard later than its mouse) misses the scan and never binds.
     * ponytail: bounded settle poll, not per-port debounce timers + a runtime
     * hot-plug path — add Port Status Change handling in xhci_poll only if a
     * device attaches later than this window. */
    uint32_t prev = 0, stable = 0;
    for (uint32_t t = 0; t < 20u && stable < 3u; t++) {   /* <= ~600ms, stable ~90ms */
        uint32_t ccs = 0;
        for (uint32_t port = 1; port <= g_xhci.max_ports; port++)
            if (r32(g_xhci.op, XHCI_OP_PORTSC_BASE + (port - 1u) * XHCI_PORT_REG_SIZE)
                & XHCI_PORTSC_CCS)
                ccs |= (1u << port);
        stable = (ccs == prev) ? stable + 1u : 0u;
        prev = ccs;
        xhci_delay_ms(30);
    }
    serial_write("[xhci] ports connected mask=");
    serial_write_hex64(prev);
    serial_write("\n");

    for (uint32_t port = 1; port <= g_xhci.max_ports; port++)
        enumerate_port(port);
    serial_write("[xhci] enumerate done hid=");
    serial_write_dec64(g_xhci.hid_count);
    serial_write("\n");
}

int xhci_init(void)
{
    g_xhci.running = 0;

    struct pci_device dev;
    if (!pci_find_class(XHCI_PCI_CLASS, &dev)) {
        serial_write("[xhci] no controller found\n");
        return -1;
    }
    serial_write("[xhci] found @ ");
    serial_write_dec64(dev.bus); serial_write(":");
    serial_write_dec64(dev.slot); serial_write(".");
    serial_write_dec64(dev.func); serial_write(" class=0c0330\n");

    /* Accept an MMIO BAR of either width: QEMU's qemu-xhci gives a 64-bit BAR0,
     * VirtualBox's xHCI a 32-bit one. Only a genuine I/O-space BAR is wrong. */
    if (!pci_bar_is_mem(dev.bar[0])) {
        serial_write("[xhci] BAR0 is not an MMIO BAR\n");
        return -2;
    }
    uint64_t bar = pci_bar_mem_base_any(dev.bar[0], dev.bar[1]);
    pci_enable_mem_bus_master(&dev);

    volatile uint8_t *cap = xhci_map_bar(bar);
    if (!cap) { serial_write("[xhci] BAR0 map failed\n"); return -3; }
    g_xhci.cap = cap;
    serial_write("[xhci] BAR0 mapped\n");

    uint32_t cap0 = r32(cap, XHCI_CAP_CAPLENGTH);
    uint8_t  caplen = xhci_caplength(cap0);
    uint16_t ver    = xhci_hciversion(cap0);
    uint32_t hcs1 = r32(cap, XHCI_CAP_HCSPARAMS1);
    uint32_t hcs2 = r32(cap, XHCI_CAP_HCSPARAMS2);
    uint32_t hcc1 = r32(cap, XHCI_CAP_HCCPARAMS1);
    g_xhci.max_slots = xhci_max_slots(hcs1);
    g_xhci.max_ports = xhci_max_ports(hcs1);
    g_xhci.ctx_size  = xhci_context_size(hcc1);
    uint32_t nscratch = xhci_max_scratchpad(hcs2);

    g_xhci.op = cap + caplen;
    g_xhci.rt = cap + xhci_rtsoff(r32(cap, XHCI_CAP_RTSOFF));
    g_xhci.db = cap + xhci_dboff(r32(cap, XHCI_CAP_DBOFF));

    /* Controller Not Ready must clear before we touch operational regs. */
    for (uint32_t i = 0; i < 1000000u; i++)
        if (!(r32(g_xhci.op, XHCI_OP_USBSTS) & XHCI_USBSTS_CNR)) break;
    if (r32(g_xhci.op, XHCI_OP_USBSTS) & XHCI_USBSTS_CNR) {
        serial_write("[xhci] controller not ready (CNR stuck)\n");
        return -4;
    }

    /* Stop (R/S=0, wait HCH=1) then reset (HCRST, wait it self-clears). */
    w32(g_xhci.op, XHCI_OP_USBCMD, r32(g_xhci.op, XHCI_OP_USBCMD) & ~XHCI_USBCMD_RS);
    for (uint32_t i = 0; i < 1000000u; i++)
        if (r32(g_xhci.op, XHCI_OP_USBSTS) & XHCI_USBSTS_HCH) break;

    w32(g_xhci.op, XHCI_OP_USBCMD, XHCI_USBCMD_HCRST);
    for (uint32_t i = 0; i < 1000000u; i++)
        if (!(r32(g_xhci.op, XHCI_OP_USBCMD) & XHCI_USBCMD_HCRST)) break;
    if (r32(g_xhci.op, XHCI_OP_USBCMD) & XHCI_USBCMD_HCRST) {
        serial_write("[xhci] reset timeout\n");
        return -5;
    }
    for (uint32_t i = 0; i < 1000000u; i++)
        if (!(r32(g_xhci.op, XHCI_OP_USBSTS) & XHCI_USBSTS_CNR)) break;

    serial_write("[xhci] reset ok caplen=");
    serial_write_dec64(caplen);
    serial_write(" hciversion=");
    serial_write_hex64(ver);
    serial_write("\n");

    /* Enable all device slots the controller advertises. */
    w32(g_xhci.op, XHCI_OP_CONFIG, g_xhci.max_slots);

    /* DCBAA — (max_slots+1) 64-bit entries; one 4 KiB page holds 512, enough. */
    uint32_t dcbaa_phys;
    g_xhci.dcbaa = dma_alloc(1, &dcbaa_phys);
    if (!g_xhci.dcbaa) return -6;

    /* Scratchpad buffers, only if the controller requests any (HCSPARAMS2). */
    if (nscratch) {
        uint32_t sp_arr_phys = 0, sp_buf_phys = 0;
        uint64_t *sp_arr = dma_alloc(1, &sp_arr_phys);
        void *sp_bufs = dma_alloc(nscratch, &sp_buf_phys);
        if (!sp_arr || !sp_bufs) return -7;
        for (uint32_t i = 0; i < nscratch; i++)
            sp_arr[i] = (uint64_t)(sp_buf_phys + i * 4096u);
        g_xhci.dcbaa[0] = (uint64_t)sp_arr_phys;   /* slot 0 = scratchpad array */
    }
    w64(g_xhci.op, XHCI_OP_DCBAAP, (uint64_t)dcbaa_phys);

    /* Command ring (producer): Link TRB terminates it, RCS matches our cycle. */
    if (ring_init(&g_xhci.cmd)) return -8;
    ring_set_link(&g_xhci.cmd);
    w64(g_xhci.op, XHCI_OP_CRCR, (uint64_t)g_xhci.cmd.phys | XHCI_CRCR_RCS);

    /* Event ring (consumer) + a one-segment ERST covering the whole page. */
    if (ring_init(&g_xhci.evt)) return -9;
    uint32_t erst_phys;
    uint32_t *erst = dma_alloc(1, &erst_phys);
    if (!erst) return -10;
    erst[0] = g_xhci.evt.phys;      /* ring segment base address lo */
    erst[1] = 0;                    /* base hi (<4 GiB) */
    erst[2] = TRBS_PER_RING;        /* segment size in TRBs */
    erst[3] = 0;
    w32(g_xhci.rt, XHCI_RT_IR0 + XHCI_IR_ERSTSZ, 1);
    w64(g_xhci.rt, XHCI_RT_IR0 + XHCI_IR_ERDP,   (uint64_t)g_xhci.evt.phys);
    w64(g_xhci.rt, XHCI_RT_IR0 + XHCI_IR_ERSTBA, (uint64_t)erst_phys);

    /* Run (R/S=1, wait HCH clears). No INTE/IMAN.IE — we poll, not interrupt. */
    w32(g_xhci.op, XHCI_OP_USBCMD, r32(g_xhci.op, XHCI_OP_USBCMD) | XHCI_USBCMD_RS);
    for (uint32_t i = 0; i < 1000000u; i++)
        if (!(r32(g_xhci.op, XHCI_OP_USBSTS) & XHCI_USBSTS_HCH)) break;
    if (r32(g_xhci.op, XHCI_OP_USBSTS) & XHCI_USBSTS_HCH) {
        serial_write("[xhci] failed to start (HCH stuck)\n");
        return -11;
    }

    g_xhci.running = 1;
    serial_write("[xhci] running (R/S set, HCH=0) slots=");
    serial_write_dec64(g_xhci.max_slots);
    serial_write(" ports=");
    serial_write_dec64(g_xhci.max_ports);
    serial_write("\n");

    /* Enumerate attached HID boot devices now, in the masked boot window. */
    xhci_enumerate();
    return 0;
}

/* ==== Phase B3/B4 — HID boot report decode into the gui_event ring ==========
 * Both keyboard and mouse reports land as interrupt-IN Transfer Events on the
 * shared event ring; xhci_poll (below) routes each to its device by slot id,
 * decodes it into the SAME push_gui_event contract PS/2 produces, and re-arms
 * the endpoint. The desktop consumer is untouched. */

/* Boot keyboard report = [modifiers, reserved, key1..key6] of HID usage ids.
 * Diff against the previous report: usages present now but not before are
 * presses, usages gone are releases — exactly the make/break stream PS/2 feeds,
 * so we reuse keyboard_decode_scancode for ASCII and emit the identical
 * push_gui_event(2, scancode, ascii, modifiers) (release => scancode|0x80,
 * ascii 0), per keyboard.c. */
static void hid_decode_kbd(struct xhci_hid *h)
{
    const uint8_t *r = h->report;
    uint8_t *prev = h->prev;
    uint32_t mods = xhci_hid_mod_to_ps2(r[0]);

    for (int i = 2; i < 8; i++) {           /* releases: in prev, not in current */
        uint8_t u = prev[i];
        if (!u) continue;
        int still = 0;
        for (int j = 2; j < 8; j++) if (r[j] == u) { still = 1; break; }
        if (!still) {
            uint8_t sc = xhci_hid_usage_to_set1(u);
            if (sc) push_gui_event(2, (uint32_t)sc | 0x80u, 0, mods);
        }
    }
    for (int i = 2; i < 8; i++) {           /* presses: in current, not in prev */
        uint8_t u = r[i];
        if (!u) continue;
        int had = 0;
        for (int j = 2; j < 8; j++) if (prev[j] == u) { had = 1; break; }
        if (!had) {
            uint8_t sc = xhci_hid_usage_to_set1(u);
            if (sc) {
                char c = keyboard_decode_scancode(sc, mods);
                push_gui_event(2, sc, (uint32_t)(unsigned char)c, mods);
                /* Proof marker: printed only after a real interrupt-IN Transfer
                 * Event was drained + decoded (never faked). code = decoded
                 * ASCII; the char is shown too when printable. */
                serial_write("[usb-hid] key code=");
                serial_write_dec64((uint64_t)(unsigned char)c);
                if (c >= 0x20 && c < 0x7f) {
                    char one[2] = { c, 0 };
                    serial_write(" '"); serial_write(one); serial_write("'");
                }
                serial_write("\n");
            }
        }
    }
    for (int i = 0; i < 8; i++) prev[i] = r[i];
}

/* Boot mouse report = [buttons, dx(int8), dy(int8)(, wheel(int8))]. Decode is the
 * pure xhci_hid_decode_mouse() (host-tested, incl. the button bits + dy flip);
 * here we just push the event and log the RAW signed wire deltas as proof. */
static void hid_decode_mouse(struct xhci_hid *h)
{
    const uint8_t *r = h->report;
    struct hid_mouse_evt e = xhci_hid_decode_mouse(r, h->ep_mps);
    push_gui_event(1, e.buttons, e.dx, e.dy_scroll);
    /* Proof marker: raw signed report deltas the driver read off the wire —
     * printed only after a real interrupt-IN Transfer Event was drained (never
     * faked). dy here is the RAW HID value (+down); the pushed event negates it. */
    {
        int rdx = (int8_t)r[1], rdy = (int8_t)r[2];
        serial_write("[usb-hid] mouse btn=");
        serial_write_dec64((uint64_t)e.buttons);
        serial_write(" dx=");
        if (rdx < 0) { serial_write("-"); serial_write_dec64((uint64_t)(-rdx)); }
        else         { serial_write_dec64((uint64_t)rdx); }
        serial_write(" dy=");
        if (rdy < 0) { serial_write("-"); serial_write_dec64((uint64_t)(-rdy)); }
        else         { serial_write_dec64((uint64_t)rdy); }
        serial_write("\n");
    }
}

/* VBox USB-tablet absolute report -> the SAME type-3 absolute gui_event the
 * VMMouse backdoor emits (mouse.c), so init.c's seamless-cursor path (absX/absY
 * scaled to the framebuffer) is reused unchanged. Decode is the pure
 * xhci_hid_decode_tablet() (host-tested); here we push and log the RAW report
 * bytes so the VBox layout/range can be verified empirically off the wire. */
static void hid_decode_tablet(struct xhci_hid *h)
{
    const uint8_t *r = h->report;
    struct hid_abs_evt e = xhci_hid_decode_tablet(r);
    push_gui_event(3, e.buttons, e.abs_x,
                   (e.abs_y & 0xFFFFu) | ((uint32_t)(uint16_t)(int16_t)e.wheel << 16));
    /* Proof marker: raw report bytes + normalized abs — printed only after a real
     * interrupt-IN Transfer Event was drained (never faked). Bounded so a moving
     * pointer (which streams reports continuously) does not flood the serial log. */
    static uint32_t logged;
    if (logged < 60u) {
        logged++;
        serial_write("[usb-hid] tablet raw=");
        for (int i = 0; i < 8; i++) { serial_write_dec64((uint64_t)r[i]); serial_write(" "); }
        serial_write("-> absX=");
        serial_write_dec64((uint64_t)e.abs_x);
        serial_write(" absY=");
        serial_write_dec64((uint64_t)e.abs_y);
        serial_write(" btn=");
        serial_write_dec64((uint64_t)e.buttons);
        serial_write("\n");
    }
}

/* Steady-state HID drain — hooked into the BSP timer tick. Drains every Transfer
 * Event currently posted on the shared event ring, routes it to the HID device
 * whose slot + interrupt-IN endpoint it names, decodes the fresh boot report,
 * and re-arms that endpoint for the next report. Non-blocking: stops as soon as
 * the ring has no new event (cycle bit mismatch). No IRQ — the controller fills
 * the ring by DMA and we notice by the cycle bit. */
void xhci_poll(void)
{
    if (!g_xhci.running) return;

    for (;;) {
        struct xhci_trb *e = &g_xhci.evt.trb[g_xhci.evt.dequeue];
        if ((e->control & XHCI_TRB_CYCLE) != g_xhci.evt.cycle) break;  /* no new event */
        struct xhci_trb ev = *e;
        g_xhci.evt.dequeue++;
        if (g_xhci.evt.dequeue >= TRBS_PER_RING) {
            g_xhci.evt.dequeue = 0;
            g_xhci.evt.cycle ^= 1u;
        }
        w64(g_xhci.rt, XHCI_RT_IR0 + XHCI_IR_ERDP,
            (uint64_t)(g_xhci.evt.phys + g_xhci.evt.dequeue * 16u) | XHCI_ERDP_EHB);

        if (xhci_trb_type(&ev) != XHCI_TRB_TRANSFER_EVT) continue;
        uint32_t slot = xhci_evt_slot_id(&ev);
        uint32_t ep   = xhci_evt_ep_id(&ev);
        uint32_t cc   = xhci_evt_completion_code(&ev);

        for (uint32_t k = 0; k < g_xhci.hid_count; k++) {
            struct xhci_hid *h = &g_xhci.hid[k];
            if (!h->present || h->slot_id != slot || h->ep_dci != ep) continue;
            if (cc == XHCI_CC_SUCCESS || cc == XHCI_CC_SHORT_PACKET) {
                if (h->proto == USB_HID_PROTO_KEYBOARD)    hid_decode_kbd(h);
                else if (h->proto == USB_HID_PROTO_TABLET) hid_decode_tablet(h);
                else                                       hid_decode_mouse(h);
            }
            hid_arm(h);   /* always re-queue so reports keep flowing */
            break;
        }
    }
}
