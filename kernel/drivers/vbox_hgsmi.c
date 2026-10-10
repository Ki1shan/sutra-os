/*
 * kernel/drivers/vbox_hgsmi.c — VBoxVGA HGSMI mechanism (the privileged half).
 *
 * Locates the VBoxVGA adapter (PCI 80EE:BEEF), maps a scratch window near the
 * top of its VRAM, builds an ARGB arrow sprite, and hands the host a
 * VBVA_MOUSE_POINTER_SHAPE command over the HGSMI guest port. Once the host has
 * the sprite it composites the cursor itself, at the real pointer position,
 * every host frame — the same zero-lag hardware cursor Kali gets on VirtualBox.
 *
 * All wire-format arithmetic (struct layout, checksum, buffer framing) is the
 * host-tested pure logic in vbox_hgsmi.h; this file only does PCI probing, the
 * VRAM mapping, and the port write. Proven only in real VirtualBox (VBoxVGA):
 * VBoxSVGA (the default) does NOT speak HGSMI, so on that controller the probe
 * finds nothing and we no-op — the software cursor in user/init.c stays.
 */

#include "vbox_hgsmi.h"
#include "vbox_vmmdev.h"
#include "pci.h"
#include "serial.h"
#include "../arch/x86_64/cpu/io.h"
#include "../arch/x86_64/mm/vmm.h"

extern uint64_t *vmm_get_active_pml4_virt(void);
extern int vmm_map(uint64_t *, uint64_t, uint64_t, uint64_t);

/* Fresh higher-half window for the VRAM scratch — distinct from xHCI's
 * 0xFFFFC00000010000 and IOAPIC's 0xFFFFC00000001000. 64 KiB. */
#define VBOX_VRAM_VIRT_BASE 0xFFFFC00000030000ULL
#define VBOX_SCRATCH_PAGES  16u          /* 64 KiB HGSMI command scratch */

/* ponytail: VRAM size hardwired to the appliance's `--vram 128` (128 MiB). The
 * HGSMI command buffer is parked 128 KiB below the top of VRAM — clear of the
 * top-64 KiB host adapter-info area and far above the ~3 MiB 1024x768x32
 * scanout. Boot the VM with less VRAM and this offset must shrink to match;
 * query the VBE LFB size to make it dynamic if that ever matters. */
#define VBOX_VRAM_SIZE    (128u * 1024u * 1024u)
#define VBOX_ADAPTER_INFO (64u * 1024u)
#define VBOX_SCRATCH_OFF  (VBOX_VRAM_SIZE - 2u * VBOX_ADAPTER_INFO)
#define AUTO_FIT_MAX_W 3840u
#define AUTO_FIT_MAX_H 2160u

static int g_vbe_present;

/* Arrow cursor, byte-for-byte the arrow[19] in user/init.c's draw_cursor():
 * 'X' = black outline, 'O' = white fill, everything else transparent. Hotspot
 * top-left (0,0). 12 wide, 19 tall. */
#define CUR_W 12u
#define CUR_H 19u
static const char *const arrow[CUR_H] = {
    "X", "XX", "XOX", "XOOX", "XOOOX", "XOOOOX", "XOOOOOX", "XOOOOOOX",
    "XOOOOOOOX", "XOOOOOOOOX", "XOOOOOXXXXX", "XOOXOOX", "XOX XOOX",
    "XX  XOOX", "X    XOOX", "     XOOX", "      XOOX", "      XOOX", "       XX",
};

void vbox_hgsmi_init(void)
{
    struct pci_device dev;
    if (!pci_find_device(VBOX_VGA_VENDOR, VBOX_VGA_DEVICE, &dev)) {
        serial_write("[hgsmi] VBoxVGA (80EE:BEEF) not present - HW cursor skipped\n");
        return;
    }
    g_vbe_present = 1;
    serial_write("[hgsmi] VBoxVGA found; BAR0=");
    serial_write_hex64(dev.bar[0]);
    serial_write("\n");

    pci_enable_mem_bus_master(&dev);

    uint64_t vram_phys = pci_bar_mem_base_any(dev.bar[0], dev.bar[1]);
    if (!vram_phys) {
        serial_write("[hgsmi] VRAM base is 0 - abort\n");
        return;
    }

    /* Map the 64 KiB scratch (uncached, like MMIO) so our store lands in VRAM
     * before the submit port write — no cache can hold it back from the host. */
    uint64_t scratch_phys = vram_phys + VBOX_SCRATCH_OFF;
    uint64_t *pml4 = vmm_get_active_pml4_virt();
    for (uint32_t i = 0; i < VBOX_SCRATCH_PAGES; i++) {
        if (!vmm_map(pml4, VBOX_VRAM_VIRT_BASE + (uint64_t)i * 0x1000ULL,
                     scratch_phys + (uint64_t)i * 0x1000ULL,
                     VMM_PRESENT | VMM_WRITE | VMM_PCD | VMM_PWT)) {
            serial_write("[hgsmi] vmm_map of VRAM scratch failed - abort\n");
            return;
        }
    }
    uint8_t *win = (uint8_t *)VBOX_VRAM_VIRT_BASE;

    /* Payload = fixed shape head + AND-mask (row-padded to 4) + ARGB image. */
    const uint32_t and_size  = ((((CUR_W + 7u) / 8u) * CUR_H) + 3u) & ~3u;
    const uint32_t argb_size = CUR_W * 4u * CUR_H;
    const uint32_t data_size =
        (uint32_t)sizeof(struct vbva_mouse_pointer_shape) + and_size + argb_size;

    struct vbva_mouse_pointer_shape *sh =
        (struct vbva_mouse_pointer_shape *)(win + sizeof(struct hgsmi_buffer_header));
    sh->result = 0;
    sh->flags  = VBOX_MOUSE_POINTER_VISIBLE | VBOX_MOUSE_POINTER_ALPHA |
                 VBOX_MOUSE_POINTER_SHAPE;
    sh->hot_x  = 0;
    sh->hot_y  = 0;
    sh->width  = CUR_W;
    sh->height = CUR_H;

    /* Alpha cursor: transparency is carried by the ARGB alpha channel, so the
     * legacy AND mask is all-zero (present only to satisfy the layout). */
    uint8_t *and_mask = sh->data;
    for (uint32_t i = 0; i < and_size; i++)
        and_mask[i] = 0x00;

    /* ARGB, stored little-endian so the host reads 0xAARRGGBB per pixel:
     * opaque black outline, opaque white fill, fully-transparent elsewhere. */
    uint32_t *argb = (uint32_t *)(sh->data + and_size);
    for (uint32_t y = 0; y < CUR_H; y++) {
        const char *row = arrow[y];
        uint32_t x = 0;
        for (; row[x] != '\0' && x < CUR_W; x++) {
            uint32_t px = 0x00000000u;
            if (row[x] == 'X')      px = 0xFF000000u;  /* opaque black */
            else if (row[x] == 'O') px = 0xFFFFFFFFu;  /* opaque white */
            argb[y * CUR_W + x] = px;
        }
        for (; x < CUR_W; x++)
            argb[y * CUR_W + x] = 0x00000000u;         /* transparent tail */
    }

    uint32_t off = hgsmi_format(win, VBOX_SCRATCH_OFF, HGSMI_CH_VBVA,
                                VBVA_MOUSE_POINTER_SHAPE, data_size);
    serial_write("[hgsmi] submit VBVA_MOUSE_POINTER_SHAPE off=");
    serial_write_hex64(off);
    serial_write(" data_size=");
    serial_write_dec64(data_size);
    serial_write("\n");

    outl(VGA_PORT_HGSMI_GUEST, off);
    serial_write("[hgsmi] hardware cursor shape uploaded\n");
}

/* VBE Dispi register write: index then data (vboxvideo_vbe.h). */
static void vbe_write(uint16_t index, uint16_t val)
{
    outw(VBE_DISPI_IOPORT_INDEX, index);
    outw(VBE_DISPI_IOPORT_DATA, val);
}

static uint16_t vbe_read(uint16_t index)
{
    outw(VBE_DISPI_IOPORT_INDEX, index);
    return inw(VBE_DISPI_IOPORT_DATA);
}

static int vbe_set_mode(uint32_t width, uint32_t height)
{
    vbe_write(VBE_DISPI_INDEX_ENABLE, 0);
    vbe_write(VBE_DISPI_INDEX_XRES, (uint16_t)width);
    vbe_write(VBE_DISPI_INDEX_YRES, (uint16_t)height);
    vbe_write(VBE_DISPI_INDEX_BPP, 32);
    vbe_write(VBE_DISPI_INDEX_VIRT_WIDTH, (uint16_t)width);
    vbe_write(VBE_DISPI_INDEX_X_OFFSET, 0);
    vbe_write(VBE_DISPI_INDEX_Y_OFFSET, 0);
    vbe_write(VBE_DISPI_INDEX_ENABLE, VBE_DISPI_ENABLED | VBE_DISPI_LFB_ENABLED);
    return vbe_read(VBE_DISPI_INDEX_XRES) == width &&
           vbe_read(VBE_DISPI_INDEX_YRES) == height &&
           vbe_read(VBE_DISPI_INDEX_BPP) == 32 &&
           (vbe_read(VBE_DISPI_INDEX_ENABLE) &
            (VBE_DISPI_ENABLED | VBE_DISPI_LFB_ENABLED)) ==
           (VBE_DISPI_ENABLED | VBE_DISPI_LFB_ENABLED);
}

static int display_apply_mode(uint32_t width, uint32_t height)
{
    if (!g_vbe_present || width == 0 || height == 0) return -1;

    if (width > AUTO_FIT_MAX_W || height > AUTO_FIT_MAX_H) {
        if ((uint64_t)width * AUTO_FIT_MAX_H >
            (uint64_t)height * AUTO_FIT_MAX_W) {
            height = (uint32_t)((uint64_t)height * AUTO_FIT_MAX_W / width);
            width = AUTO_FIT_MAX_W;
        } else {
            width = (uint32_t)((uint64_t)width * AUTO_FIT_MAX_H / height);
            height = AUTO_FIT_MAX_H;
        }
    }
    if (width < 800u || height < 600u) {
        serial_write("[hgsmi] host display size is below desktop minimum; resize rejected\n");
        return -1;
    }

    uint64_t phys = 0, current_w = 0, current_h = 0, pitch = 0, bpp = 0;
    extern void vga_console_get_framebuffer(uint64_t *, uint64_t *, uint64_t *,
                                             uint64_t *, uint64_t *);
    vga_console_get_framebuffer(&phys, &current_w, &current_h, &pitch, &bpp);
    if (!phys || bpp != 32u) {
        serial_write("[hgsmi] no usable 32bpp framebuffer; resize skipped\n");
        return -1;
    }
    if (width == current_w && height == current_h) return 0;

    serial_write("[hgsmi] resizing display to ");
    serial_write_dec64(width);
    serial_write("x");
    serial_write_dec64(height);
    serial_write("\n");

    if (!vbe_set_mode(width, height)) {
        serial_write("[hgsmi] VBE rejected requested mode; restoring previous mode\n");
        if (!vbe_set_mode((uint32_t)current_w, (uint32_t)current_h))
            serial_write("[hgsmi] ERROR: previous VBE mode could not be restored\n");
        return -1;
    }

    extern void vga_console_set_mode(uint64_t, uint64_t, uint64_t);
    vga_console_set_mode(width, height, (uint64_t)width * 4u);
    return 1;
}

/* Auto-fit the display to the VirtualBox window — the second half of the "like
 * Kali" behaviour (the first was the host-drawn cursor). The host told us its
 * desired size during vbox_vmmdev_init; here we reprogram the VBoxVGA VBE Dispi
 * registers to that mode and tell the console the new geometry, so INIT lays the
 * desktop out full-window instead of leaving a fixed canvas the window scrolls.
 *
 * MUST be called after the last kernel framebuffer paint and before INIT runs:
 * the LFB base is unchanged by a Dispi mode-set, but the kernel's HHDM mapping
 * only covers Limine's original (smaller) framebuffer, so the kernel must not
 * draw at the larger geometry. INIT maps the framebuffer itself from the
 * physical base for the new pitch*height, so it is unaffected.
 *
 * Fail-safe: if the host wanted nothing (QEMU, or no reply) or the mode already
 * matches, the Limine boot mode is left exactly as-is.
 *
 * The desktop buffer is now sized to a generous 4K ceiling instead of a hard
 * 1080p clamp, so big monitors are used without being cropped. */
void vbox_display_autofit(void)
{
    if (!g_vbe_present) {
        serial_write("[hgsmi] VBoxVGA not present - display auto-fit unavailable\n");
        return;
    }
    uint32_t w = 0, h = 0;
    if (!vbox_vmmdev_wanted_display(&w, &h)) {
        serial_write("[hgsmi] no host display size - keeping Limine mode\n");
        return;
    }
    (void)display_apply_mode(w, h);
}

int vbox_display_poll(void)
{
    if (!g_vbe_present) return 0;

    uint32_t w = 0, h = 0;
    int rc = vbox_vmmdev_poll_display(&w, &h);
    if (rc <= 0) {
        if (rc < 0) serial_write("[hgsmi] host display-size query failed\n");
        return rc;
    }
    return display_apply_mode(w, h);
}

int vbox_display_set_mode(uint32_t width, uint32_t height)
{
    return display_apply_mode(width, height);
}
