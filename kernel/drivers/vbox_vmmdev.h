/*
 * kernel/drivers/vbox_vmmdev.h — VirtualBox VMMDev guest<->host control device
 * (PCI 80EE:CAFE): the absolute-mouse / host-drawn-cursor handshake.
 *
 * The "Kali feel" on VirtualBox — one crisp cursor, zero lag, correct
 * direction, no fast-motion jumps — is NOT software cursor drawing. It is the
 * host compositing a hardware cursor at the real pointer position, which the
 * host only does once the guest asks for absolute pointing via VMMDev
 * (VMMDEVREQ_SET_MOUSE_STATUS + VMMDEV_MOUSE_GUEST_CAN_ABSOLUTE). VMMDev is
 * present under BOTH VBoxVGA and VMSVGA (Kali runs VMSVGA), so this is the
 * common piece; the graphics controller only decides how the cursor *sprite*
 * is delivered (we ship VBoxVGA + HGSMI, see vbox_hgsmi.h).
 *
 * Wire format lifted byte-for-byte from the in-kernel Linux vboxguest driver
 * (drivers/virt/vboxguest/vmmdev.h + include/uapi/linux/vbox_vmmdev_types.h,
 * MIT, Oracle/Hans de Goede) so we talk to the host exactly the way a proven
 * driver does. Pure/mechanism split (cf. vbox_hgsmi.h): the packed structs and
 * the request-fill helper are hardware-independent and host-tested in
 * tests/kernel/test_vbox_vmmdev.c; the PCI/port-I/O mechanism (find device,
 * outl the buffer's physical address, read back rc) is in vbox_vmmdev.c and
 * proven only in real VirtualBox.
 */

#ifndef BUDDY_VBOX_VMMDEV_H
#define BUDDY_VBOX_VMMDEV_H

#include <stdint.h>

/* VMMDev PCI id — the guest<->host control device. */
#define VBOX_VMMDEV_VENDOR 0x80EEu
#define VBOX_VMMDEV_DEVICE 0xCAFEu

/* A request is submitted by writing the buffer's 32-bit PHYSICAL address as a
 * single outl to (io_base + VMMDEV_PORT_OFF_REQUEST). The host processes it
 * synchronously and writes rc + any output fields back into the same buffer. */
#define VMMDEV_PORT_OFF_REQUEST 0u
#define VMMDEV_REQUEST_HEADER_VERSION 0x10001u

/* enum vmmdev_request_type values we use (vbox_vmmdev_types.h). */
#define VMMDEVREQ_GET_MOUSE_STATUS   1u
#define VMMDEVREQ_SET_MOUSE_STATUS   2u
#define VMMDEVREQ_REPORT_GUEST_INFO 50u
/* GetDisplayChangeRequest2 (type 54): the host's preferred screen size — what
 * makes the desktop auto-fit the VirtualBox window like Kali, instead of a
 * fixed-mode canvas the window scrolls around. Verified byte-exact against
 * VirtualBox's own include/VBox/VMMDev.h (struct is 24+20=44 bytes). */
#define VMMDEVREQ_GET_DISPLAY_CHANGE_REQUEST2 54u

/* SetGuestCapabilities (type 56): or_mask/not_mask of VMMDEV_GUEST_SUPPORTS_*
 * bits. Reporting GRAPHICS is what makes the host start sending the window size
 * via GetDisplayChangeRequest (verified vs the in-kernel vboxguest header). */
#define VMMDEVREQ_SET_GUEST_CAPABILITIES 56u

/* header event-ack bit. Setting eventAck to this when querying latches the
 * host's PENDING display-change request and returns it (plain query with 0 only
 * echoes the last-read mode, which at boot is empty) — so this is how the guest
 * actually learns the window size. VMMDEV_EVENT_DISPLAY_CHANGE_REQUEST = BIT(2). */
#define VMMDEV_EVENT_DISPLAY_CHANGE_REQUEST (1u << 2)

/* ReportGuestInfo is the request that UNLOCKS the host dispatcher. VBox's
 * VMMDev refuses every non-exempt request with VERR_NOT_SUPPORTED (-37) until
 * the guest reports its info (sets fu32AdditionsOk). We must send this before
 * SET_MOUSE_STATUS or the absolute-mouse handshake is rejected.
 *
 * interface_version must satisfy the host's IS_OK macro:
 *   HIWORD(v) == HIWORD(VMMDEV_VERSION) && LOWORD(v) <= LOWORD(VMMDEV_VERSION)
 * so reporting VMMDEV_VERSION itself (major 1, minor 4) is accepted and the
 * handler returns VINF_SUCCESS(0); anything else risks VERR_VERSION_MISMATCH. */
#define VMMDEV_VERSION        0x00010004u
#define VMMDEV_OSTYPE_LINUX26 0x53000u
#define VMMDEV_OSTYPE_X64     (1u << 8)  /* BIT(8) */

/* Mouse feature flags (vmmdev.h). GUEST_CAN_ABSOLUTE is the handshake bit: it
 * makes the host switch to absolute pointing and composite the hardware cursor
 * (the sprite uploaded via HGSMI) instead of leaving the guest to software-draw
 * it. The host echoes HOST_WANTS_ABSOLUTE back once it has accepted. */
#define VMMDEV_MOUSE_GUEST_CAN_ABSOLUTE   (1u << 0)
#define VMMDEV_MOUSE_HOST_WANTS_ABSOLUTE  (1u << 1)
#define VMMDEV_MOUSE_NEW_PROTOCOL         (1u << 4)

/* Guest capability bits (vmmdev.h). GRAPHICS = BIT(2): tells the host the guest
 * handles dynamic resolution changes, so VBox posts the window size. Without it,
 * GetDisplayChangeRequest stays empty (the "wants 0x0" that pins the desktop to
 * Limine's 1024x768 boot mode). Verified against the in-kernel vboxguest header. */
#define VMMDEV_GUEST_SUPPORTS_GRAPHICS    (1u << 2)

/* header.requestor. The field was added in VBox 6.0; a guest that has not
 * reported requestor-info support (we never send ReportGuestInfo2 with that
 * feature bit) MUST send the legacy sentinel, or the host's request dispatcher
 * rejects every request with VERR_NOT_SUPPORTED (-37). VMMDEV_REQUESTOR_LEGACY
 * is UINT32_MAX. ponytail: fixed legacy value; only negotiate real requestor
 * info if a future feature needs per-request trust levels. */
#define VMMDEV_REQUESTOR_LEGACY 0xFFFFFFFFu

/* --- packed wire structs (vmmdev.h) --------------------------------------- */

/* 24-byte generic request header. */
struct vmmdev_request_header {
    uint32_t size;         /* IN: size of the whole request incl. body   */
    uint32_t version;      /* IN: VMMDEV_REQUEST_HEADER_VERSION           */
    uint32_t request_type; /* IN: enum vmmdev_request_type                */
    int32_t  rc;           /* OUT: host return code (>=0 == success)      */
    uint32_t reserved1;    /* MBZ                                         */
    uint32_t requestor;    /* IN: VMMDEV_REQUESTOR_*                       */
} __attribute__((packed));

/* 24 + 12 = 36-byte mouse status request. GET and SET share this layout. */
struct vmmdev_mouse_status {
    struct vmmdev_request_header header;
    uint32_t mouse_features; /* VMMDEV_MOUSE_* (IN for SET, OUT for GET)   */
    int32_t  pointer_pos_x;  /* OUT for GET, range 0..0xFFFF; ignored SET  */
    int32_t  pointer_pos_y;
} __attribute__((packed));

/* 24 + 8 = 32-byte guest-info report. Unlocks the host dispatcher. */
struct vmmdev_guest_info {
    struct vmmdev_request_header header;
    uint32_t interface_version; /* IN: VMMDEV_VERSION                         */
    uint32_t os_type;           /* IN: VMMDEV_OSTYPE_*                         */
} __attribute__((packed));

/* 24 + 8 = 32-byte capability set/clear (vmmdev_mask). or_mask sets bits,
 * not_mask clears them; used by SET_GUEST_CAPABILITIES. */
struct vmmdev_mask {
    struct vmmdev_request_header header;
    uint32_t or_mask;  /* IN: VMMDEV_GUEST_SUPPORTS_* bits to set   */
    uint32_t not_mask; /* IN: bits to clear                         */
} __attribute__((packed));

/* 24 + 20 = 44-byte display-change request. xres/yres/bpp are OUT (host's
 * desired mode); event_ack IN (set to VMMDEV_EVENT_DISPLAY_CHANGE_REQUEST to
 * latch+read the pending request); display IN (0 = primary screen). */
struct vmmdev_display_change_request2 {
    struct vmmdev_request_header header;
    uint32_t xres;      /* OUT */
    uint32_t yres;      /* OUT */
    uint32_t bpp;       /* OUT */
    uint32_t event_ack; /* IN  */
    uint32_t display;   /* IN  */
} __attribute__((packed));

_Static_assert(sizeof(struct vmmdev_request_header) == 24, "vmmdev header must be 24 bytes");
_Static_assert(sizeof(struct vmmdev_mouse_status) == 36, "vmmdev mouse status must be 36 bytes");
_Static_assert(sizeof(struct vmmdev_guest_info) == 32, "vmmdev guest info must be 32 bytes");
_Static_assert(sizeof(struct vmmdev_mask) == 32, "vmmdev mask must be 32 bytes");
_Static_assert(sizeof(struct vmmdev_display_change_request2) == 44, "vmmdev display change must be 44 bytes");

/* --- pure helpers (host-tested) ------------------------------------------- */

/* Stamp a ReportGuestInfo request in place. Reporting VMMDEV_VERSION as the
 * interface version is what the host's IS_OK check accepts. */
static inline void vmmdev_init_guest_info(struct vmmdev_guest_info *g)
{
    g->header.size         = (uint32_t)sizeof(*g);
    g->header.version      = VMMDEV_REQUEST_HEADER_VERSION;
    g->header.request_type = VMMDEVREQ_REPORT_GUEST_INFO;
    g->header.rc           = 0;
    g->header.reserved1    = 0;
    g->header.requestor    = VMMDEV_REQUESTOR_LEGACY;
    g->interface_version   = VMMDEV_VERSION;
    g->os_type             = VMMDEV_OSTYPE_LINUX26 | VMMDEV_OSTYPE_X64;
}

/* Stamp a SetGuestCapabilities request in place (or_mask bits set, not_mask
 * cleared). Reporting VMMDEV_GUEST_SUPPORTS_GRAPHICS is what prompts the host to
 * send the window size. */
static inline void vmmdev_init_mask(struct vmmdev_mask *m, uint32_t request_type,
                                    uint32_t or_mask, uint32_t not_mask)
{
    m->header.size         = (uint32_t)sizeof(*m);
    m->header.version      = VMMDEV_REQUEST_HEADER_VERSION;
    m->header.request_type = request_type;
    m->header.rc           = 0;
    m->header.reserved1    = 0;
    m->header.requestor    = VMMDEV_REQUESTOR_LEGACY;
    m->or_mask             = or_mask;
    m->not_mask            = not_mask;
}


/* Stamp a mouse-status request in place: header (size/version/type/requestor,
 * rc + reserved cleared) and the feature mask; position fields zeroed. */
static inline void vmmdev_init_mouse_status(struct vmmdev_mouse_status *m,
                                            uint32_t request_type,
                                            uint32_t features)
{
    m->header.size         = (uint32_t)sizeof(*m);
    m->header.version      = VMMDEV_REQUEST_HEADER_VERSION;
    m->header.request_type = request_type;
    m->header.rc           = 0;
    m->header.reserved1    = 0;
    m->header.requestor    = VMMDEV_REQUESTOR_LEGACY;
    m->mouse_features      = features;
    m->pointer_pos_x       = 0;
    m->pointer_pos_y       = 0;
}

/* Stamp a GetDisplayChangeRequest2 in place. event_ack is normally
 * VMMDEV_EVENT_DISPLAY_CHANGE_REQUEST so the host returns the pending (desired)
 * mode; xres/yres/bpp are OUT and left zero for the host to fill. */
static inline void vmmdev_init_display_change(struct vmmdev_display_change_request2 *d,
                                              uint32_t event_ack)
{
    d->header.size         = (uint32_t)sizeof(*d);
    d->header.version      = VMMDEV_REQUEST_HEADER_VERSION;
    d->header.request_type = VMMDEVREQ_GET_DISPLAY_CHANGE_REQUEST2;
    d->header.rc           = 0;
    d->header.reserved1    = 0;
    d->header.requestor    = VMMDEV_REQUESTOR_LEGACY;
    d->xres                = 0;
    d->yres                = 0;
    d->bpp                 = 0;
    d->event_ack           = event_ack;
    d->display             = 0;
}

/* --- mechanism (vbox_vmmdev.c, VirtualBox-only) --------------------------- */

/* Locate the VMMDev and request absolute pointing so the host draws the
 * hardware cursor. No-op (and a serial note) when the device is absent — e.g.
 * under plain QEMU without the vbox device. */
void vbox_vmmdev_init(void);

/* 1 iff the host accepted the handshake and is compositing the hardware cursor
 * (so userspace should suppress its software cursor); 0 otherwise. */
int vbox_vmmdev_host_cursor_active(void);

/* Read the host's live absolute pointer position (0..0xFFFF per axis). Returns
 * 1 and fills *x,*y when absolute pointing is active; 0 otherwise. Safe to call
 * from the mouse IRQ (reuses the single init-time request buffer; init is done
 * and IRQs don't nest). Lets the guest cursor track the host pointer 1:1
 * instead of accumulating relative PS/2 deltas. */
int vbox_vmmdev_read_abs(int32_t *x, int32_t *y);

/* The host's preferred screen size (queried once at init). Returns 1 and fills
 * *w,*h if the host reported a usable mode; 0 otherwise (QEMU, or host gave
 * nothing — caller leaves the Limine framebuffer mode untouched). */
int vbox_vmmdev_wanted_display(uint32_t *w, uint32_t *h);

/* Query the host's live primary-display size. Returns 1 with a pending/current
 * mode, 0 when no size is available, and -1 when the VMMDev request fails. */
int vbox_vmmdev_poll_display(uint32_t *w, uint32_t *h);

#endif /* BUDDY_VBOX_VMMDEV_H */
