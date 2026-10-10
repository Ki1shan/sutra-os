/*
 * tests/kernel/test_xhci.c — host unit tests for the pure xHCI logic in xhci.h.
 *
 * xhci.h's bit layout (capability/runtime register-offset extraction, TRB
 * pack/unpack, event-TRB field decode, ring cycle-bit arithmetic, the HID
 * usage->set-1 scancode table) is hardware-independent and compiled/executed
 * here on the host with no MMIO — the real MMIO+DMA mechanism in xhci.c is
 * proven only in QEMU/VirtualBox. Build/run:
 *   gcc -Wall -Wextra -Ikernel/include -o /tmp/test_xhci tests/kernel/test_xhci.c
 *   /tmp/test_xhci
 */

#include <stdio.h>
#include <stdint.h>
#include "../../kernel/drivers/xhci.h"

static int tests_run = 0;
static int tests_failed = 0;

#define CHECK(cond, msg) do { \
    tests_run++; \
    if (!(cond)) { tests_failed++; printf("FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); } \
    else { printf("PASS: %s\n", msg); } \
} while (0)

static void test_cap_regs(void)
{
    printf("\n-- capability register field extraction --\n");

    /* CAPLENGTH is byte 0, HCIVERSION is [31:16] of the same dword. */
    uint32_t cap0 = ((uint32_t)0x0110u << 16) | 0x20u;
    CHECK(xhci_caplength(cap0) == 0x20u, "caplength is byte 0");
    CHECK(xhci_hciversion(cap0) == 0x0110u, "hciversion is [31:16]");

    /* HCSPARAMS1: MaxSlots [7:0], MaxPorts [31:24]. */
    uint32_t hcs1 = ((uint32_t)0x08u << 24) | 0x40u;
    CHECK(xhci_max_slots(hcs1) == 0x40u, "max slots is [7:0]");
    CHECK(xhci_max_ports(hcs1) == 0x08u, "max ports is [31:24]");

    /* HCCPARAMS1 bit2 (CSZ): 0 => 32-byte, 1 => 64-byte contexts. */
    CHECK(xhci_context_size(0u) == 32u, "CSZ clear -> 32-byte contexts");
    CHECK(xhci_context_size(1u << 2) == 64u, "CSZ set -> 64-byte contexts");

    /* DBOFF/RTSOFF carry reserved low bits that must be masked off. */
    CHECK(xhci_dboff(0x2000u | 0x3u) == 0x2000u, "dboff masks low 2 bits");
    CHECK(xhci_rtsoff(0x1000u | 0x1Fu) == 0x1000u, "rtsoff masks low 5 bits");
}

static void test_scratchpad(void)
{
    printf("\n-- max scratchpad = Hi[25:21]<<5 | Lo[31:27] --\n");

    /* Lo field alone: 5 in bits [31:27]. */
    CHECK(xhci_max_scratchpad(5u << 27) == 5u, "low scratchpad field only");
    /* Hi+Lo: value 37 = (1<<5)|5 -> Hi=1 in [25:21], Lo=5 in [31:27]. */
    CHECK(xhci_max_scratchpad((1u << 21) | (5u << 27)) == 37u, "high+low scratchpad fields combine");
    /* Zero means the controller asks for no scratchpad buffers. */
    CHECK(xhci_max_scratchpad(0u) == 0u, "no scratchpad requested");
}

static void test_trb_pack(void)
{
    printf("\n-- TRB dword3 pack/unpack --\n");

    /* Compose a Setup-stage control dword: type=SETUP, flags IDT|IOC, cycle=1. */
    uint32_t ctrl = xhci_trb_ctrl(XHCI_TRB_SETUP, XHCI_TRB_IDT | XHCI_TRB_IOC, 1u);
    struct xhci_trb t = { 0, 0, 0, ctrl };
    CHECK(xhci_trb_type(&t) == XHCI_TRB_SETUP, "trb type round-trips through [15:10]");
    CHECK(xhci_trb_cycle(&t) == 1u, "cycle bit round-trips");
    CHECK((ctrl & XHCI_TRB_IDT) && (ctrl & XHCI_TRB_IOC), "flag bits preserved");

    /* xhci_trb_ctrl must never let a caller's stray bit0 override the cycle. */
    uint32_t ctrl0 = xhci_trb_ctrl(XHCI_TRB_NORMAL, 0x1u, 0u);
    CHECK((ctrl0 & 0x1u) == 0u, "cycle argument owns bit0, not flags");
}

static void test_event_decode(void)
{
    printf("\n-- event-TRB field decode --\n");

    struct xhci_trb e = { 0, 0, 0, 0 };
    e.status  = ((uint32_t)XHCI_CC_SUCCESS << 24) | 0x000102u; /* code + length */
    e.control = ((uint32_t)7u << 24) | ((uint32_t)XHCI_TRB_CMD_COMPL_EVT << 10);
    CHECK(xhci_evt_completion_code(&e) == XHCI_CC_SUCCESS, "completion code is status[31:24]");
    CHECK(xhci_evt_trb_length(&e) == 0x102u, "residual length is status[23:0]");
    CHECK(xhci_evt_slot_id(&e) == 7u, "slot id is control[31:24]");

    /* Transfer event: endpoint DCI in control[20:16] (here DCI 3 = EP1 IN). */
    struct xhci_trb te = { 0, 0, 0, 0 };
    te.control = ((uint32_t)5u << 24) | (3u << 16) | ((uint32_t)XHCI_TRB_TRANSFER_EVT << 10);
    CHECK(xhci_evt_slot_id(&te) == 5u, "transfer-event slot id is control[31:24]");
    CHECK(xhci_evt_ep_id(&te) == 3u, "transfer-event endpoint id is control[20:16]");

    struct xhci_trb ps = { 0, 0, 0, 0 };
    ps.param_lo = (uint32_t)3u << 24;   /* port 3 in [31:24] */
    CHECK(xhci_portsc_evt_port(&ps) == 3u, "port-status-change port is param_lo[31:24]");
}

static void test_dci(void)
{
    printf("\n-- device context index --\n");
    CHECK(xhci_dci(0, 0) == 1u, "EP0 control is DCI 1");
    CHECK(xhci_dci(1, 1) == 3u, "EP1 IN is DCI 3 (2n+1)");
    CHECK(xhci_dci(1, 0) == 2u, "EP1 OUT is DCI 2 (2n)");
    CHECK(xhci_dci(2, 1) == 5u, "EP2 IN is DCI 5");
}

static void test_ring_advance(void)
{
    printf("\n-- ring cycle-bit advance + wrap --\n");

    uint32_t cap = 256u;          /* full page: index 255 is the Link TRB slot */
    uint32_t cycle = 1u;
    uint32_t idx = 0u;

    idx = xhci_ring_advance(idx, cap, &cycle);
    CHECK(idx == 1u && cycle == 1u, "plain advance: index++ no toggle");

    /* Walk up to the last usable index (254), still no wrap. */
    idx = 253u; cycle = 1u;
    idx = xhci_ring_advance(idx, cap, &cycle);
    CHECK(idx == 254u && cycle == 1u, "advance to last usable slot (254) no toggle");

    /* Crossing into the Link slot wraps to 0 and toggles the cycle. */
    idx = xhci_ring_advance(idx, cap, &cycle);
    CHECK(idx == 0u && cycle == 0u, "wrap at Link slot resets index and toggles cycle");

    /* A second full lap toggles back to 1. */
    idx = 254u;
    idx = xhci_ring_advance(idx, cap, &cycle);
    CHECK(idx == 0u && cycle == 1u, "second wrap toggles cycle back");
}

static void test_hid_map(void)
{
    printf("\n-- HID boot keyboard usage -> set-1 make code --\n");
    CHECK(xhci_hid_usage_to_set1(0x04) == 0x1E, "usage 'a' -> set-1 0x1E");
    CHECK(xhci_hid_usage_to_set1(0x1D) == 0x2C, "usage 'z' -> set-1 0x2C");
    CHECK(xhci_hid_usage_to_set1(0x1E) == 0x02, "usage '1' -> set-1 0x02");
    CHECK(xhci_hid_usage_to_set1(0x27) == 0x0B, "usage '0' -> set-1 0x0B");
    CHECK(xhci_hid_usage_to_set1(0x28) == 0x1C, "usage Enter -> set-1 0x1C");
    CHECK(xhci_hid_usage_to_set1(0x2C) == 0x39, "usage Space -> set-1 0x39");
    CHECK(xhci_hid_usage_to_set1(0x00) == 0, "usage 0 (no key) -> 0");
    CHECK(xhci_hid_usage_to_set1(0x3A) == 0, "usage 0x3A (F1, out of boot table) -> 0");
    CHECK(xhci_hid_usage_to_set1(0xFF) == 0, "out-of-range usage -> 0");
}

static void test_hid_modifiers(void)
{
    printf("\n-- HID boot-keyboard modifier byte -> PS/2 modifier bitfield --\n");
    /* HID bits: 0 LCtrl,1 LShift,2 LAlt,3 LGui,4 RCtrl,5 RShift,6 RAlt,7 RGui.
     * PS/2 field: bit0 Shift, bit1 Ctrl, bit2 Alt, bit3 GUI. */
    CHECK(xhci_hid_mod_to_ps2(0x00) == 0, "no modifiers -> 0");
    CHECK(xhci_hid_mod_to_ps2(0x02) == 1u, "LShift -> Shift(bit0)");
    CHECK(xhci_hid_mod_to_ps2(0x20) == 1u, "RShift -> Shift(bit0)");
    CHECK(xhci_hid_mod_to_ps2(0x01) == 2u, "LCtrl -> Ctrl(bit1)");
    CHECK(xhci_hid_mod_to_ps2(0x10) == 2u, "RCtrl -> Ctrl(bit1)");
    CHECK(xhci_hid_mod_to_ps2(0x04) == 4u, "LAlt -> Alt(bit2)");
    CHECK(xhci_hid_mod_to_ps2(0x08) == 8u, "LGui -> GUI(bit3)");
    /* Ctrl+Shift held together folds to both PS/2 bits. */
    CHECK(xhci_hid_mod_to_ps2(0x03) == 3u, "LCtrl+LShift -> Ctrl|Shift");
    CHECK(xhci_hid_mod_to_ps2(0xFF) == 0xFu, "all HID mods -> Shift|Ctrl|Alt|GUI");
}

static void test_usb_descriptor(void)
{
    printf("\n-- USB config-descriptor walk -> HID boot interrupt-IN endpoint --\n");

    /* A canned boot-keyboard configuration: config(9) + interface(9) +
     * HID class descriptor(9, must be skipped) + interrupt-IN endpoint(7). */
    static const uint8_t kbd_cfg[] = {
        /* config */    9, USB_DT_CONFIG, 34, 0, 1, 1, 0, 0xA0, 50,
        /* interface */ 9, USB_DT_INTERFACE, 0, 0, 1,
                        USB_CLASS_HID, USB_HID_SUBCLASS_BOOT, USB_HID_PROTO_KEYBOARD, 0,
        /* HID desc  */ 9, 0x21, 0x11, 0x01, 0, 1, 0x22, 63, 0,
        /* endpoint  */ 7, USB_DT_ENDPOINT, 0x81, 0x03, 8, 0, 0x0A,
    };
    struct usb_hid_iface k = {0,0,0,0,0,0};
    CHECK(usb_find_hid_boot_ep(kbd_cfg, sizeof kbd_cfg, USB_HID_PROTO_KEYBOARD, &k) == 1,
          "boot keyboard interface found");
    CHECK(k.iface_num == 0, "keyboard interface number 0");
    CHECK(k.proto == USB_HID_PROTO_KEYBOARD, "keyboard protocol reported");
    CHECK(k.ep_addr == 0x81 && k.ep_num == 1, "keyboard int-IN endpoint 0x81 / ep1");
    CHECK(k.ep_mps == 8, "keyboard endpoint max packet size 8");
    CHECK(k.ep_interval == 0x0A, "keyboard endpoint bInterval preserved");

    /* Asking for a mouse in a keyboard-only config must NOT match. */
    struct usb_hid_iface none = {9,9,9,9,9,9};
    CHECK(usb_find_hid_boot_ep(kbd_cfg, sizeof kbd_cfg, USB_HID_PROTO_MOUSE, &none) == 0,
          "mouse protocol absent from keyboard config -> not found");

    /* A boot mouse: proto 2, endpoint 0x82, 4-byte reports. */
    static const uint8_t mouse_cfg[] = {
        9, USB_DT_CONFIG, 25, 0, 1, 1, 0, 0xA0, 50,
        9, USB_DT_INTERFACE, 0, 0, 1,
           USB_CLASS_HID, USB_HID_SUBCLASS_BOOT, USB_HID_PROTO_MOUSE, 0,
        7, USB_DT_ENDPOINT, 0x82, 0x03, 4, 0, 0x0A,
    };
    struct usb_hid_iface m = {0,0,0,0,0,0};
    CHECK(usb_find_hid_boot_ep(mouse_cfg, sizeof mouse_cfg, USB_HID_PROTO_MOUSE, &m) == 1,
          "boot mouse interface found");
    CHECK(m.ep_addr == 0x82 && m.ep_mps == 4, "mouse int-IN endpoint 0x82 / mps 4");

    /* A truncated buffer (endpoint header cut off) must fail cleanly, not read
     * past the end. */
    struct usb_hid_iface t = {0,0,0,0,0,0};
    CHECK(usb_find_hid_boot_ep(kbd_cfg, 20u, USB_HID_PROTO_KEYBOARD, &t) == 0,
          "truncated config (endpoint missing) -> not found, no overrun");
}

static void test_hid_mouse_decode(void)
{
    printf("\n-- HID boot mouse report -> push_gui_event(1,...) fields --\n");

    /* buttons in r[0]&7, dx=r[1], dy = NEGATED r[2] (HID +down -> PS/2 Y-up). */
    uint8_t left_right[] = { 0x01, 10, 0, 0 };
    struct hid_mouse_evt e = xhci_hid_decode_mouse(left_right, 4);
    CHECK(e.buttons == 1u, "left button (bit0) decodes to buttons=1");
    CHECK(e.dx == 10u, "dx=+10 passes through");
    CHECK((e.dy_scroll & 0xFFu) == 0u, "dy=0 -> 0");

    /* Right + middle held: r[0]=0x06 -> buttons 6. */
    uint8_t rm[] = { 0x06, 0, 0, 0 };
    CHECK(xhci_hid_decode_mouse(rm, 4).buttons == 6u, "right|middle -> buttons=6");

    /* Only the low 3 bits are buttons; stray high bits are masked off. */
    uint8_t stray[] = { 0xF8, 0, 0, 0 };
    CHECK(xhci_hid_decode_mouse(stray, 4).buttons == 0u, "high report bits masked out of buttons");
    uint8_t allbtn[] = { 0xFF, 0, 0, 0 };
    CHECK(xhci_hid_decode_mouse(allbtn, 4).buttons == 7u, "all three buttons -> 7");

    /* Negative dx sign-extends into a byte; dy is negated then byte-packed. */
    uint8_t neg[] = { 0x00, (uint8_t)-5, 3, 0 };   /* dx=-5, HID dy=+3 -> event dy=-3 */
    e = xhci_hid_decode_mouse(neg, 4);
    CHECK(e.dx == 0xFBu, "dx=-5 -> 0xFB byte");
    CHECK((e.dy_scroll & 0xFFu) == 0xFDu, "HID dy=+3 negated -> -3 = 0xFD byte");

    /* Wheel sign-extends into the high 16 bits (only when mps>=4). */
    uint8_t wheel_up[]   = { 0, 0, 0, 1 };
    uint8_t wheel_down[] = { 0, 0, 0, (uint8_t)-1 };
    CHECK((xhci_hid_decode_mouse(wheel_up, 4).dy_scroll >> 16) == 1u, "wheel +1 -> high16 = 1");
    CHECK((xhci_hid_decode_mouse(wheel_down, 4).dy_scroll >> 16) == 0xFFFFu, "wheel -1 -> high16 = 0xFFFF");

    /* A 3-byte boot mouse (mps<4) must NOT read r[3] as a wheel. */
    uint8_t three[] = { 0, 0, 0, 0x7F };   /* r[3] present in buffer but mps=3 */
    CHECK((xhci_hid_decode_mouse(three, 3).dy_scroll >> 16) == 0u, "mps<4 ignores r[3] wheel byte");
}

static void test_hid_tablet_decode(void)
{
    printf("\n-- VBox USB-tablet absolute report -> push_gui_event(3,...) fields --\n");

    /* Layout (confirmed on the wire): [r0..3 header/buttons], Y at r[4..5],
     * X at r[6..7] (16-bit LE); X/Y logical 0..0x7FFF map STRAIGHT through
     * (<<1 to 0..0xFFFF), no mirror, no negate — physical top-left drives the
     * cursor to the framebuffer top-left. r[4..5]=Y drove the working vertical
     * motion; r[6..7]=X was the missing horizontal axis (cursor pinned left
     * until read). */
    uint8_t mid[] = { 0, 0x00, 0, 0, 0xFF, 0x3F, 0xFF, 0x3F };  /* X=Y=0x3FFF (mid) */
    struct hid_abs_evt e = xhci_hid_decode_tablet(mid);
    CHECK(e.abs_x == 0x7FFEu, "rawX=0x3FFF -> absX 0x7FFE (mid screen)");
    CHECK(e.abs_y == 0x7FFEu, "Y=0x3FFF -> absY 0x7FFE (mid screen)");
    CHECK(e.buttons == 0u, "no buttons -> 0");

    /* Raw origin -> framebuffer origin on both axes. */
    uint8_t origin[] = { 0, 0, 0, 0, 0, 0, 0, 0 };
    e = xhci_hid_decode_tablet(origin);
    CHECK(e.abs_x == 0u, "rawX=0 -> absX 0 (left edge)");
    CHECK(e.abs_y == 0u, "Y=0 -> absY 0 (top edge)");
    uint8_t full[] = { 0, 0, 0, 0, 0xFF, 0x7F, 0xFF, 0x7F };  /* X=Y=0x7FFF (max) */
    e = xhci_hid_decode_tablet(full);
    CHECK(e.abs_x == 0xFFFFu, "rawX=0x7FFF -> absX 0xFFFF (right edge, clamped)");
    CHECK(e.abs_y == 0xFFFFu, "Y=0x7FFF -> absY 0xFFFF (bottom edge, clamped)");

    /* Vertical drag with raw X=0 (host pointer at the LEFT): absX pins to the
     * left edge, absY tracks. Regression guard for the r[6..7]=X / r[4..5]=Y
     * offsets and the no-mirror decode. */
    uint8_t left_mid[] = { 0, 0, 0, 0, 0x7B, 0x68, 0, 0 };  /* rawX=0, Y=0x687B */
    e = xhci_hid_decode_tablet(left_mid);
    CHECK(e.abs_x == 0u, "rawX=0 -> absX 0 (left edge)");
    CHECK(e.abs_y == (0x687Bu << 1), "Y=0x687B -> absY doubled");

    /* Horizontal-only sweep near the top: raw X varies (direct), Y at floor. */
    uint8_t top_x[] = { 0, 0, 0, 0, 0, 0, 0x00, 0x40 };  /* Y=0, rawX=0x4000 */
    e = xhci_hid_decode_tablet(top_x);
    CHECK(e.abs_y == 0u, "top edge -> absY 0");
    CHECK(e.abs_x == 0x8000u, "rawX=0x4000 -> absX 0x8000 (direct <<1)");

    /* Buttons: HID L/R/M bits 0/1/2 at r[1]; only low 3 kept. */
    uint8_t btns[] = { 0, 0x07, 0, 0, 0, 0, 0, 0 };
    CHECK(xhci_hid_decode_tablet(btns).buttons == 7u, "all three buttons -> 7");
    uint8_t stray[] = { 0, 0xF8, 0, 0, 0, 0, 0, 0 };
    CHECK(xhci_hid_decode_tablet(stray).buttons == 0u, "high report bits masked out of buttons");
    uint8_t rbtn[] = { 0, 0x02, 0, 0, 0, 0, 0, 0 };
    CHECK(xhci_hid_decode_tablet(rbtn).buttons == 2u, "right button (bit1) -> buttons=2");
}

int main(void)
{
    test_cap_regs();
    test_scratchpad();
    test_trb_pack();
    test_event_decode();
    test_dci();
    test_ring_advance();
    test_hid_map();
    test_hid_modifiers();
    test_usb_descriptor();
    test_hid_mouse_decode();
    test_hid_tablet_decode();

    printf("\n=== %d/%d tests passed ===\n", tests_run - tests_failed, tests_run);
    return tests_failed == 0 ? 0 : 1;
}
