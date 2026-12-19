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

/* ---- Phase 4.4: generic VBE Dispi probe + negotiated mode list -------------
 * The Bochs/QEMU Dispi interface (ports 0x1CE/0x1CF) is NOT VBox-specific:
 * QEMU's std VGA implements the very same registers the VBoxVGA driver uses.
 * Until now g_vbe_present was set only on the VBoxVGA PCI match, so on QEMU
 * every mode-set was refused and the guest was pinned to Limine's boot mode.
 * The probe below detects the interface itself, so negotiation works on both
 * hypervisors.
 *
 * Negotiation is honest, not a hardcoded table: each candidate is written to
 * the (disabled) hardware and read BACK — QEMU/VBox clamp over-max writes to
 * their real maximum, so a readback mismatch means "this hardware cannot do
 * this mode" and the mode is not offered. The current mode is restored after,
 * so probing costs one brief blank at boot and nothing else. */
static int g_dispi_present;
static uint16_t g_dispi_id;
static uint32_t g_mode_w[10];
static uint32_t g_mode_h[10];
static uint32_t g_mode_count;

static void vbe_write(uint16_t index, uint16_t val);
static uint16_t vbe_read(uint16_t index);
static int vbe_set_mode(uint32_t width, uint32_t height);
static int display_apply_mode(uint32_t width, uint32_t height);
static void display_dispi_probe(void);
static void display_modes_probe(void);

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
    /* Phase 4.4: detect the Dispi interface FIRST (QEMU std VGA has it too),
     * then negotiate the real mode list — before anything display-related
     * decides what it can and cannot do. The VBoxVGA PCI check below gates
     * only the HGSMI hardware-cursor path, which IS VBox-specific. */
    display_dispi_probe();
    if (g_dispi_present) {
        display_modes_probe();
    }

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

/* Detect the Dispi interface itself. The ID register is the standard probe:
 * write the highest version we know, read back — hardware that supports less
 * clamps or ignores the write, so readback != written means "try lower".
 * A legacy VGA with no dispi returns garbage (typically 0xFFFF) and the
 * ladder bottoms out: display mode-setting then stays honestly unavailable. */
static void display_dispi_probe(void)
{
    static const uint16_t ids[] = { 0xB0C5u, 0xB0C4u, 0xB0C3u,
                                    0xB0C2u, 0xB0C1u, 0xB0C0u };
    g_dispi_present = 0;
    for (uint32_t i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
        vbe_write(VBE_DISPI_INDEX_ID, ids[i]);
        if (vbe_read(VBE_DISPI_INDEX_ID) == ids[i]) {
            g_dispi_present = 1;
            g_dispi_id = ids[i];
            g_vbe_present = 1;   /* display_apply_mode() gates on this */
            serial_write("[display] dispi present id=0x");
            serial_write_hex64(g_dispi_id);
            serial_write("\n");
            return;
        }
    }
    serial_write("[display] no VBE dispi interface - mode-setting unavailable\n");
}

/* Ask the hardware which modes it really supports. Every candidate is written
 * while the display is DISABLED and read back; only exact round-trips are
 * offered. The current mode is re-applied afterwards, so the console geometry
 * (and everything derived from it) is untouched. Runs once, at boot. */
static void display_modes_probe(void)
{
    static const uint32_t cand[][2] = {
        { 800, 600 },  { 1024, 768 },  { 1280, 720 }, { 1280, 800 },
        { 1366, 768 }, { 1440, 900 },  { 1600, 1200 }, { 1920, 1080 },
    };
    if (!g_dispi_present) return;

    uint64_t phys = 0, cw = 0, ch = 0, pt = 0, bp = 0;
    extern void vga_console_get_framebuffer(uint64_t *, uint64_t *, uint64_t *,
                                            uint64_t *, uint64_t *);
    vga_console_get_framebuffer(&phys, &cw, &ch, &pt, &bp);
    if (!phys || bp != 32u) {
        serial_write("[display] modes: no usable current fb - probe skipped\n");
        return;
    }

    g_mode_count = 0;
    vbe_write(VBE_DISPI_INDEX_ENABLE, 0);
    for (uint32_t i = 0; i < sizeof(cand) / sizeof(cand[0]); i++) {
        vbe_write(VBE_DISPI_INDEX_XRES, (uint16_t)cand[i][0]);
        vbe_write(VBE_DISPI_INDEX_YRES, (uint16_t)cand[i][1]);
        vbe_write(VBE_DISPI_INDEX_BPP, 32);
        if (vbe_read(VBE_DISPI_INDEX_XRES) == cand[i][0] &&
            vbe_read(VBE_DISPI_INDEX_YRES) == cand[i][1] &&
            vbe_read(VBE_DISPI_INDEX_BPP) == 32 &&
            g_mode_count < 10u) {
            g_mode_w[g_mode_count] = cand[i][0];
            g_mode_h[g_mode_count] = cand[i][1];
            g_mode_count++;
        }
    }
    /* Restore the boot mode so the console keeps the geometry everything
     * (splash, boot bar, INIT's first layout) was computed against. */
    if (!vbe_set_mode((uint32_t)cw, (uint32_t)ch)) {
        serial_write("[display] ERROR: boot mode could not be restored after probe\n");
    }

    serial_write("[display] negotiated modes:");
    for (uint32_t i = 0; i < g_mode_count; i++) {
        serial_write(" ");
        serial_write_dec64(g_mode_w[i]);
        serial_write("x");
        serial_write_dec64(g_mode_h[i]);
    }
    serial_write("\n");
}

/* For SYS_DISPLAY_MODES: copy the negotiated list + current mode. Returns the
 * count (0 with dispi absent — honest, not an error). */
uint32_t display_modes_get(uint32_t *out_w, uint32_t *out_h, uint32_t cap)
{
    uint64_t phys = 0, cw = 0, ch = 0, pt = 0, bp = 0;
    extern void vga_console_get_framebuffer(uint64_t *, uint64_t *, uint64_t *,
                                            uint64_t *, uint64_t *);
    vga_console_get_framebuffer(&phys, &cw, &ch, &pt, &bp);
    if (out_w && out_h) {
        if (cap > 10u) cap = 10u;
        for (uint32_t i = 0; i < g_mode_count && i < cap; i++) {
            out_w[i] = g_mode_w[i];
            out_h[i] = g_mode_h[i];
        }
    }
    (void)cw; (void)ch;
    return g_mode_count;
}

/* Phase 4.4 boot proof, kernel-side (the ring-3 side is user/display_test.c
 * driven over the AI bridge). Proves, on the REAL hardware, in order:
 *   1. a negotiated mode can be applied and get_fb reports it,
 *   2. an over-max mode is REJECTED by readback mismatch and the running
 *      mode survives untouched,
 *   3. the boot mode is restored exactly.
 * Runs before the final boot paint, after which the restored geometry makes
 * the repaint safe. */
void display_selftest(void)
{
    if (!g_dispi_present) {
        serial_write("[display] selftest skipped: no dispi (honest)\n");
        return;
    }
    uint64_t phys = 0, ow = 0, oh = 0, op = 0, ob = 0;
    extern void vga_console_get_framebuffer(uint64_t *, uint64_t *, uint64_t *,
                                            uint64_t *, uint64_t *);
    vga_console_get_framebuffer(&phys, &ow, &oh, &op, &ob);

    /* 1. apply a negotiated mode (one different from the boot mode if the
     *    boot mode happens to already be 1280x720). */
    uint32_t tw = (ow == 1280 && oh == 720) ? 1024u : 1280u;
    uint32_t th = (tw == 1280) ? 720u : 768u;
    int rc = display_apply_mode(tw, th);
    uint64_t w1 = 0, h1 = 0, p1 = 0, b1 = 0;
    vga_console_get_framebuffer(&phys, &w1, &h1, &p1, &b1);
    if (rc > 0 && w1 == tw && h1 == th && p1 == tw * 4u) {
        serial_write("[display] selftest: set mode applied and reported: ");
        serial_write_dec64(w1); serial_write("x"); serial_write_dec64(h1);
        serial_write(" pitch "); serial_write_dec64(p1);
        serial_write("\n");
    } else {
        serial_write("[display] selftest FAIL: set mode rc=");
        serial_write_dec64(rc);
        serial_write("\n");
    }

    /* 2. an over-max mode must be rejected by the readback gate, with the
     *    running mode surviving. */
    int rc2 = display_apply_mode(3000, 1600);
    uint64_t w2 = 0, h2 = 0, p2 = 0, b2 = 0;
    vga_console_get_framebuffer(&phys, &w2, &h2, &p2, &b2);
    if (rc2 < 0 && w2 == w1 && h2 == h1) {
        serial_write("[display] selftest: over-max 3000x1600 rejected by hardware, mode intact\n");
    } else {
        serial_write("[display] selftest FAIL: over-max mode rc=");
        serial_write_dec64(rc2);
        serial_write("\n");
    }

    /* 3. restore the boot mode exactly. */
    int rc3 = display_apply_mode((uint32_t)ow, (uint32_t)oh);
    uint64_t w3 = 0, h3 = 0, p3 = 0, b3 = 0;
    vga_console_get_framebuffer(&phys, &w3, &h3, &p3, &b3);
    if (rc3 >= 0 && w3 == ow && h3 == oh) {
        serial_write("[display] selftest: boot mode restored: ");
        serial_write_dec64(w3); serial_write("x"); serial_write_dec64(h3);
        serial_write("\n");
    } else {
        serial_write("[display] selftest FAIL: restore rc=");
        serial_write_dec64(rc3);
        serial_write("\n");
    }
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
