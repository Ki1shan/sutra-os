/*
 * kernel/drivers/vbox_hgsmi.h — pure HGSMI/VBVA wire format for the VirtualBox
 * VBoxVGA adapter (host-drawn hardware cursor + dynamic display resize).
 *
 * Kali's "smooth mouse" on VirtualBox is not software cursor rendering: the
 * guest hands the host a cursor sprite once (VBVA_MOUSE_POINTER_SHAPE) and the
 * host composites it at the real pointer position every host frame — zero lag,
 * one cursor, pixel-aligned. Dynamic resize is the same channel (mode hints +
 * VBE reprogram). This is the exact protocol the in-kernel Linux `vboxvideo`
 * DRM driver speaks (MIT, Oracle/Hans de Goede); the numbers below are lifted
 * from its vboxvideo.h / hgsmi_defs.h / vboxvideo_vbe.h so we talk to the host
 * byte-for-byte the way a proven driver does — no guessing.
 *
 * Pure/mechanism split (cf. xhci.h/pci.h): the packed structs, the buffer
 * layout, and the one-at-a-time checksum are hardware-independent and live here,
 * host-tested in tests/kernel/test_vbox_hgsmi.c. The MMIO/VRAM/port-I/O
 * mechanism (map VRAM, write the buffer, outl the offset) is in vbox_hgsmi.c and
 * proven only in real VirtualBox.
 */

#ifndef BUDDY_VBOX_HGSMI_H
#define BUDDY_VBOX_HGSMI_H

#include <stdint.h>
#include <stddef.h>

/* VBoxVGA PCI id (adapter carrying the HGSMI/VBE interface). */
#define VBOX_VGA_VENDOR 0x80EEu
#define VBOX_VGA_DEVICE 0xBEEFu

/* Port I/O (vboxvideo_vbe.h). Buffer submit hands a VRAM-relative offset to the
 * host as a 32-bit outl to the guest port; VBE index/data reprogram the mode. */
#define VGA_PORT_HGSMI_HOST  0x3B0u
#define VGA_PORT_HGSMI_GUEST 0x3D0u
#define VBE_DISPI_IOPORT_INDEX 0x01CEu
#define VBE_DISPI_IOPORT_DATA  0x01CFu

/* VBE Dispi register indices used for dynamic resize. */
#define VBE_DISPI_INDEX_ID          0x0u
#define VBE_DISPI_INDEX_XRES        0x1u
#define VBE_DISPI_INDEX_YRES        0x2u
#define VBE_DISPI_INDEX_BPP         0x3u
#define VBE_DISPI_INDEX_ENABLE      0x4u
#define VBE_DISPI_INDEX_VIRT_WIDTH  0x6u
#define VBE_DISPI_INDEX_VIRT_HEIGHT 0x7u
#define VBE_DISPI_INDEX_X_OFFSET    0x8u
#define VBE_DISPI_INDEX_Y_OFFSET    0x9u
#define VBE_DISPI_ENABLED           0x01u
#define VBE_DISPI_LFB_ENABLED       0x40u

/* HGSMI channels (hgsmi_channels.h). */
#define HGSMI_CH_HGSMI 0x01u   /* setup/config                                  */
#define HGSMI_CH_VBVA  0x02u   /* video acceleration: cursor, screen info, hints */

/* Sequence flags in the buffer header (hgsmi_defs.h). A single self-contained
 * buffer (our only case) is SEQ_SINGLE. */
#define HGSMI_BUFFER_HEADER_F_SEQ_SINGLE 0x00u

/* VBVA guest->host command ids carried in channel_info on HGSMI_CH_VBVA. */
#define VBVA_INFO_SCREEN         6u
#define VBVA_MOUSE_POINTER_SHAPE 8u
#define VBVA_INFO_CAPS           12u
#define VBVA_QUERY_MODE_HINTS    19u
#define VBVA_REPORT_INPUT_MAPPING 20u
#define VBVA_CURSOR_POSITION     21u

/* Mouse pointer shape flags (vboxvideo.h). ALPHA => data[] carries a 32bpp ARGB
 * image whose alpha channel is honoured; SHAPE => a shape is supplied; VISIBLE
 * => draw it. The host forces VISIBLE when a shape is given. */
#define VBOX_MOUSE_POINTER_VISIBLE 0x0001u
#define VBOX_MOUSE_POINTER_ALPHA   0x0002u
#define VBOX_MOUSE_POINTER_SHAPE   0x0004u

/* VBVA_INFO_CAPS / cursor capability negotiation. */
#define VBVACAPS_IRQ                        0x00000004u
#define VBOX_VBVA_CURSOR_CAPABILITY_HARDWARE (1u << 1)

/* --- packed wire structs (hgsmi_defs.h / vboxvideo.h) ---------------------- */

/* 16-byte buffer header. For SEQ_SINGLE the 8-byte union is two zero reserved
 * dwords. channel routes to the subsystem, channel_info is the command id. */
struct hgsmi_buffer_header {
    uint32_t data_size;    /* bytes of payload following this header */
    uint8_t  flags;        /* HGSMI_BUFFER_HEADER_F_SEQ_*           */
    uint8_t  channel;      /* HGSMI_CH_*                            */
    uint16_t channel_info; /* command id, opaque to HGSMI itself    */
    uint32_t reserved1;    /* SEQ_SINGLE: 0 */
    uint32_t reserved2;    /* SEQ_SINGLE: 0 */
} __attribute__((packed));

/* 8-byte trailer. checksum is a one-at-a-time hash over (submit offset, header,
 * tail.reserved) — deliberately NOT over the checksum field itself. */
struct hgsmi_buffer_tail {
    uint32_t reserved;     /* must be 0 */
    uint32_t checksum;
} __attribute__((packed));

/* VBVA_MOUSE_POINTER_SHAPE payload; data[] = AND-mask then ARGB (see below). */
struct vbva_mouse_pointer_shape {
    int32_t  result;   /* set to 0 (VINF_SUCCESS) by guest */
    uint32_t flags;    /* VBOX_MOUSE_POINTER_*             */
    uint32_t hot_x;
    uint32_t hot_y;
    uint32_t width;
    uint32_t height;
    uint8_t  data[];
} __attribute__((packed));

/* VBVA_CURSOR_POSITION payload. */
struct vbva_cursor_position {
    uint32_t report_position; /* 1 = guest is reporting where it put the cursor */
    uint32_t x;
    uint32_t y;
} __attribute__((packed));

/* VBVA_REPORT_INPUT_MAPPING payload: the rectangle host pointer coords map into
 * (origin + extent of the guest's usable screen). Lets the host translate its
 * absolute pointer to a framebuffer pixel for the hardware cursor. */
struct vbva_report_input_mapping {
    int32_t  x;
    int32_t  y;
    uint32_t cx;
    uint32_t cy;
} __attribute__((packed));

/* VBVA_INFO_CAPS payload. */
struct vbva_caps {
    int32_t  rc;
    uint32_t caps;
} __attribute__((packed));

/* --- pure helpers (host-tested) -------------------------------------------- */

/* One-at-a-Time Hash (Bob Jenkins), byte-for-byte as vbox_hgsmi.c's
 * hgsmi_checksum: hash over the 4-byte submit offset, the 16-byte header, then
 * exactly the first 4 bytes of the tail (its reserved field, skipping the
 * checksum slot itself). Relies on 32-bit unsigned wraparound. */
static inline uint32_t hgsmi_hash_process(uint32_t hash, const uint8_t *data, size_t size)
{
    while (size--) {
        hash += *data++;
        hash += (hash << 10);
        hash ^= (hash >> 6);
    }
    return hash;
}

static inline uint32_t hgsmi_hash_end(uint32_t hash)
{
    hash += (hash << 3);
    hash ^= (hash >> 11);
    hash += (hash << 15);
    return hash;
}

static inline uint32_t hgsmi_checksum(uint32_t offset,
                                      const struct hgsmi_buffer_header *header,
                                      const struct hgsmi_buffer_tail *tail)
{
    uint32_t c = hgsmi_hash_process(0, (const uint8_t *)&offset, sizeof(offset));
    c = hgsmi_hash_process(c, (const uint8_t *)header, sizeof(*header));
    c = hgsmi_hash_process(c, (const uint8_t *)tail, 4); /* not the checksum itself */
    return hgsmi_hash_end(c);
}

/*
 * Format an HGSMI buffer in place and return the value to outl to the guest
 * port. Layout at `hdr_va`:
 *   [hgsmi_buffer_header][data_size bytes payload][hgsmi_buffer_tail]
 * The caller has already written the payload; this stamps header + tail +
 * checksum.
 *
 * `hdr_va` is where the header actually lives in our address space (a mapped
 * VRAM virtual address). `submit_off` is that same buffer's byte offset from
 * VRAM base — the value handed to the host and bound into the checksum. These
 * differ: we access VRAM through a higher-half window, but the host addresses
 * it relative to VRAM base. (In the host test they coincide via hdr=buf+off.)
 *
 * Returns submit_off for convenience (outl(submit_off, VGA_PORT_HGSMI_GUEST)).
 */
static inline uint32_t hgsmi_format(void *hdr_va, uint32_t submit_off,
                                    uint8_t channel, uint16_t channel_info,
                                    uint32_t data_size)
{
    struct hgsmi_buffer_header *h = (struct hgsmi_buffer_header *)hdr_va;
    struct hgsmi_buffer_tail   *t =
        (struct hgsmi_buffer_tail *)((uint8_t *)hdr_va + sizeof(*h) + data_size);

    h->data_size    = data_size;
    h->flags        = HGSMI_BUFFER_HEADER_F_SEQ_SINGLE;
    h->channel      = channel;
    h->channel_info = channel_info;
    h->reserved1    = 0;
    h->reserved2    = 0;

    t->reserved = 0;
    t->checksum = hgsmi_checksum(submit_off, h, t);
    return submit_off;
}

/* Total VRAM bytes a formatted buffer occupies for a given payload size. */
static inline uint32_t hgsmi_buffer_bytes(uint32_t data_size)
{
    return (uint32_t)(sizeof(struct hgsmi_buffer_header) + data_size +
                      sizeof(struct hgsmi_buffer_tail));
}

/* --- mechanism (vbox_hgsmi.c, VirtualBox-only) ----------------------------- */

/* Locate the VBoxVGA adapter and upload the hardware cursor sprite. No-op (and
 * a serial note) when the adapter is absent — e.g. under VBoxSVGA or QEMU. */
void vbox_hgsmi_init(void);

/* Reprogram the VBoxVGA VBE Dispi mode to the host's wanted window size (queried
 * by vbox_vmmdev_init) so the desktop fills the VirtualBox window. No-op under
 * QEMU / no host size / already-matching mode. MUST run after the last kernel
 * framebuffer paint and before INIT runs (see vbox_hgsmi.c). */
void vbox_display_autofit(void);

/* Poll and apply a live VirtualBox host-window resize. Returns 1 when the mode
 * changed, 0 when unchanged/unavailable, or -1 when the request/mode set fails. */
int vbox_display_poll(void);

/* Restore a known framebuffer mode after a userspace mapping-growth failure. */
int vbox_display_set_mode(uint32_t width, uint32_t height);

/* ---- Phase 4.4: generic VBE Dispi negotiation (QEMU + VirtualBox) --------- */

/* Boot-time: detect the Dispi interface and negotiate the mode list (see
 * vbox_hgsmi.c). Also runs the boot self-test when called via kernel_main. */
void display_selftest(void);

/* Copy up to `cap` negotiated (hardware-verified) modes into out_w/out_h.
 * Returns how many were negotiated; 0 honestly means "none". */
uint32_t display_modes_get(uint32_t *out_w, uint32_t *out_h, uint32_t cap);

#endif /* BUDDY_VBOX_HGSMI_H */
