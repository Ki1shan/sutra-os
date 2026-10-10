/*
 * kernel/drivers/xhci.h — USB HID over xHCI (Workstream B). See ADR-0019.
 *
 * A real modern machine (and UEFI-only / cloud VMs) has no PS/2 port; keyboard
 * and mouse arrive over USB on an xHCI host controller — the same Intel eXtensible
 * Host Controller Interface that VirtualBox's "USB 3.0 (xHCI)" controller and QEMU's
 * `qemu-xhci` implement. This driver detects that controller on PCI, brings it up,
 * enumerates an attached HID boot-protocol keyboard/mouse, and feeds their reports
 * into the SAME in-kernel gui_event ring PS/2 produces into (mouse.c push_gui_event),
 * so the desktop keeps working unchanged. PS/2 stays in place alongside.
 *
 * Split like every driver here: the PURE, hardware-independent bit layout — xHCI
 * register-offset math, TRB pack/unpack, ring cycle-bit logic, HID-report decode —
 * is `static inline` HERE and host-tested in tests/kernel/test_xhci.c with no MMIO.
 * The mechanism (real MMIO, DMA rings, controller reset/enumeration) is in xhci.c
 * and proven in QEMU (and VirtualBox) by injected key/pointer events reaching the
 * desktop. Scope: HID BOOT protocol only, poll the event ring at timer rate (no
 * xHCI interrupt wiring), single controller, no external hubs, no hot-unplug churn.
 */

#ifndef BUDDY_XHCI_H
#define BUDDY_XHCI_H

#include <stdint.h>

/* PCI class code for a USB xHCI controller: base 0x0C (serial bus), sub 0x03
 * (USB), prog-IF 0x30 (xHCI). Fixed by the USB spec across every board. */
#define XHCI_PCI_CLASS 0x0C0330u

/* ---- Capability register offsets (from BAR0 base) --------------------------*/
#define XHCI_CAP_CAPLENGTH   0x00  /* byte: length of cap regs = op-reg offset  */
#define XHCI_CAP_HCIVERSION  0x02  /* word                                      */
#define XHCI_CAP_HCSPARAMS1  0x04  /* MaxSlots[7:0] MaxIntrs[18:8] MaxPorts[31:24]*/
#define XHCI_CAP_HCSPARAMS2  0x08  /* holds Max Scratchpad Buffer count         */
#define XHCI_CAP_HCCPARAMS1  0x10  /* AC64[0] CSZ[2] xECP[31:16]                 */
#define XHCI_CAP_DBOFF       0x14  /* doorbell array offset [31:2]               */
#define XHCI_CAP_RTSOFF      0x18  /* runtime reg space offset [31:5]            */

/* ---- Operational register offsets (from BAR0 + CAPLENGTH) ------------------*/
#define XHCI_OP_USBCMD    0x00  /* R/S[0] HCRST[1] INTE[2] HSEE[3]              */
#define XHCI_OP_USBSTS    0x04  /* HCH[0] HSE[2] EINT[3] PCD[4] CNR[11] HCE[12] */
#define XHCI_OP_PAGESIZE  0x08
#define XHCI_OP_DNCTRL    0x14
#define XHCI_OP_CRCR      0x18  /* Command Ring Control (64-bit)                */
#define XHCI_OP_DCBAAP    0x30  /* Device Context Base Addr Array Ptr (64-bit)  */
#define XHCI_OP_CONFIG    0x38  /* MaxSlotsEn[7:0]                              */
#define XHCI_OP_PORTSC_BASE 0x400 /* PORTSC[n] = base + (n-1)*0x10             */
#define XHCI_PORT_REG_SIZE  0x10

/* USBCMD / USBSTS bits */
#define XHCI_USBCMD_RS    (1u << 0)
#define XHCI_USBCMD_HCRST (1u << 1)
#define XHCI_USBCMD_INTE  (1u << 2)
#define XHCI_USBSTS_HCH   (1u << 0)
#define XHCI_USBSTS_CNR   (1u << 11)

/* CRCR bits */
#define XHCI_CRCR_RCS (1u << 0)   /* Ring Cycle State */

/* PORTSC bits */
#define XHCI_PORTSC_CCS (1u << 0)   /* Current Connect Status */
#define XHCI_PORTSC_PED (1u << 1)   /* Port Enabled/Disabled  */
#define XHCI_PORTSC_PR  (1u << 4)   /* Port Reset             */
#define XHCI_PORTSC_PP  (1u << 9)   /* Port Power             */
#define XHCI_PORTSC_CSC (1u << 17)  /* Connect Status Change (RW1C) */
#define XHCI_PORTSC_PRC (1u << 21)  /* Port Reset Change (RW1C)     */
/* When writing PORTSC you must NOT re-assert the RW1C change bits nor clear PED
 * (PED is write-1-to-clear-to-disable). This mask keeps only the bits safe to
 * carry across a read-modify-write, per xHCI 4.19 / 5.4.8. */
#define XHCI_PORTSC_RW1C_MASK 0x00FE0000u  /* all the change (RW1C) bits [23:17] */

/* ---- Runtime register offsets (from BAR0 + RTSOFF) -------------------------*/
#define XHCI_RT_IR0        0x20  /* Interrupter 0 register set                 */
#define XHCI_IR_IMAN       0x00  /* IP[0] IE[1]                                */
#define XHCI_IR_IMOD       0x04
#define XHCI_IR_ERSTSZ     0x08  /* Event Ring Segment Table Size [15:0]       */
#define XHCI_IR_ERSTBA     0x10  /* ERST Base Address (64-bit)                 */
#define XHCI_IR_ERDP       0x18  /* Event Ring Dequeue Pointer (64-bit)        */
#define XHCI_ERDP_EHB      (1u << 3)  /* Event Handler Busy (RW1C)             */

/* ---- Doorbell ---- target values -------------------------------------------*/
#define XHCI_DB_HOST      0u   /* doorbell[0] = command ring                   */
/* For slot doorbells the target is the Device Context Index (DCI): EP0=1,
 * EP n OUT = 2n, EP n IN = 2n+1. */

/* ---- TRB (Transfer Request Block) — 16 bytes, four dwords ------------------*/
struct xhci_trb {
    uint32_t param_lo;   /* dword0: buffer ptr lo / immediate                  */
    uint32_t param_hi;   /* dword1: buffer ptr hi                              */
    uint32_t status;     /* dword2: transfer length / completion code+len      */
    uint32_t control;    /* dword3: cycle[0] ... TRB Type[15:10]               */
};

/* TRB types (dword3 bits 15:10) */
#define XHCI_TRB_NORMAL        1u
#define XHCI_TRB_SETUP         2u
#define XHCI_TRB_DATA          3u
#define XHCI_TRB_STATUS        4u
#define XHCI_TRB_LINK          6u
#define XHCI_TRB_ENABLE_SLOT   9u
#define XHCI_TRB_DISABLE_SLOT  10u
#define XHCI_TRB_ADDRESS_DEV   11u
#define XHCI_TRB_CONFIG_EP     12u
#define XHCI_TRB_EVAL_CONTEXT  13u
#define XHCI_TRB_RESET_EP      14u
#define XHCI_TRB_NOOP_CMD      23u
#define XHCI_TRB_TRANSFER_EVT  32u
#define XHCI_TRB_CMD_COMPL_EVT 33u
#define XHCI_TRB_PORT_STS_EVT  34u

/* Completion codes (event TRB status bits 31:24) */
#define XHCI_CC_SUCCESS        1u
#define XHCI_CC_STALL          6u
#define XHCI_CC_SHORT_PACKET   13u

/* Endpoint types (EP context dword1 bits 5:3) */
#define XHCI_EPTYPE_CONTROL    4u
#define XHCI_EPTYPE_INT_IN     7u

/* Control-transfer TRT (Setup TRB dword3 transfer type, bits 17:16) */
#define XHCI_TRT_NO_DATA       0u
#define XHCI_TRT_IN_DATA       3u

/* dword3 control-bit flags shared across TRB kinds */
#define XHCI_TRB_CYCLE  (1u << 0)
#define XHCI_TRB_ENT    (1u << 1)  /* Evaluate Next TRB (used on Link/chained)  */
#define XHCI_TRB_IOC    (1u << 5)  /* Interrupt On Completion                   */
#define XHCI_TRB_IDT    (1u << 6)  /* Immediate Data (Setup stage)              */
#define XHCI_TRB_TC     (1u << 1)  /* Toggle Cycle (Link TRB)                   */

/* ---- pure bit layout (host-tested, no MMIO) --------------------------------*/

static inline uint8_t  xhci_caplength(uint32_t cap0)   { return (uint8_t)(cap0 & 0xFFu); }
static inline uint16_t xhci_hciversion(uint32_t cap0)  { return (uint16_t)(cap0 >> 16); }

static inline uint8_t  xhci_max_slots(uint32_t hcs1)   { return (uint8_t)(hcs1 & 0xFFu); }
static inline uint8_t  xhci_max_ports(uint32_t hcs1)   { return (uint8_t)((hcs1 >> 24) & 0xFFu); }

/* Max Scratchpad Buffers = Hi[25:21] << 5 | Lo[31:27] (xHCI 5.3.4). */
static inline uint32_t xhci_max_scratchpad(uint32_t hcs2)
{
    uint32_t hi = (hcs2 >> 21) & 0x1Fu;
    uint32_t lo = (hcs2 >> 27) & 0x1Fu;
    return (hi << 5) | lo;
}

/* Context size: HCCPARAMS1 bit2 (CSZ) 0 => 32-byte contexts, 1 => 64-byte. */
static inline uint32_t xhci_context_size(uint32_t hcc1) { return (hcc1 & (1u << 2)) ? 64u : 32u; }

/* DBOFF/RTSOFF are the whole dword with their low reserved bits masked. */
static inline uint32_t xhci_dboff(uint32_t dboff)   { return dboff & ~0x3u; }
static inline uint32_t xhci_rtsoff(uint32_t rtsoff) { return rtsoff & ~0x1Fu; }

/* TRB type field lives in dword3 bits 15:10. */
static inline uint32_t xhci_trb_type(const struct xhci_trb *t) { return (t->control >> 10) & 0x3Fu; }
static inline uint32_t xhci_trb_cycle(const struct xhci_trb *t) { return t->control & XHCI_TRB_CYCLE; }
/* Compose a dword3 control value: type in [15:10], plus caller flags, plus cycle. */
static inline uint32_t xhci_trb_ctrl(uint32_t type, uint32_t flags, uint32_t cycle)
{
    return ((type & 0x3Fu) << 10) | (flags & ~0x1u) | (cycle & 0x1u);
}

/* Event TRB completion code = status dword bits 31:24. */
static inline uint32_t xhci_evt_completion_code(const struct xhci_trb *t) { return (t->status >> 24) & 0xFFu; }
/* Transfer-event residual/transferred length = status bits 23:0. */
static inline uint32_t xhci_evt_trb_length(const struct xhci_trb *t) { return t->status & 0xFFFFFFu; }
/* Command-completion / port-status events carry the slot id / port in dword3 24:31. */
static inline uint32_t xhci_evt_slot_id(const struct xhci_trb *t) { return (t->control >> 24) & 0xFFu; }
/* Transfer-event endpoint id (the completing endpoint's DCI) = control bits [20:16]. */
static inline uint32_t xhci_evt_ep_id(const struct xhci_trb *t) { return (t->control >> 16) & 0x1Fu; }
/* Port Status Change event: affected port number is param_lo bits 31:24. */
static inline uint32_t xhci_portsc_evt_port(const struct xhci_trb *t) { return (t->param_lo >> 24) & 0xFFu; }

/* Device Context Index for endpoint number `ep` and direction (1=IN): EP0 ctrl
 * is DCI 1; EP n IN = 2n+1, EP n OUT = 2n. */
static inline uint32_t xhci_dci(uint32_t ep_num, int in) { return ep_num == 0 ? 1u : (2u * ep_num + (in ? 1u : 0u)); }

/* Cycle-bit ring advance: given the current enqueue index and ring capacity
 * (TRBs, INCLUDING the terminal Link TRB slot), return the next index and, via
 * *cycle, the toggled producer cycle when the Link TRB is crossed. Pure ring
 * arithmetic — the Link TRB sits at index (cap-1) and wraps to 0. */
static inline uint32_t xhci_ring_advance(uint32_t idx, uint32_t cap, uint32_t *cycle)
{
    idx++;
    if (idx >= cap - 1u) {           /* reached the Link TRB slot -> wrap */
        idx = 0;
        *cycle ^= 1u;
    }
    return idx;
}

/* ---- HID boot keyboard: USB usage id -> scancode-set-1 make code -----------*/
/* Boot keyboard report = [modifiers, reserved, key1..key6], each key a HID
 * usage id (HID Usage Table §10, keyboard/keypad page 0x07). We map the ids the
 * boot protocol emits to set-1 make codes, then hand them to keyboard_decode.c
 * exactly like a PS/2 byte. Fixed, host-tested table — pure, no device
 * dependence. Returns 0 for usage ids that produce no set-1 make code we decode. */
static inline uint8_t xhci_hid_usage_to_set1(uint8_t usage)
{
    /* Sparse table over the boot-keyboard usage range 0x04..0x39 (letters,
     * digits, punctuation, Enter/Esc/BS/Tab/Space). Index 0 => no mapping. */
    static const uint8_t map[0x3A] = {
        /* 0x00 */ 0, 0, 0, 0,
        /* 0x04 a..0x1D z */
        0x1E, 0x30, 0x2E, 0x20, 0x12, 0x21, 0x22, 0x23,
        0x17, 0x24, 0x25, 0x26, 0x32, 0x31, 0x18, 0x19,
        0x10, 0x13, 0x1F, 0x14, 0x16, 0x2F, 0x11, 0x2D,
        0x15, 0x2C,
        /* 0x1E 1..0x27 0 */
        0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09,
        0x0A, 0x0B,
        /* 0x28 Enter, 0x29 Esc, 0x2A Backspace, 0x2B Tab, 0x2C Space */
        0x1C, 0x01, 0x0E, 0x0F, 0x39,
        /* 0x2D - 0x2E = 0x2F [ 0x30 ] 0x31 backslash 0x32 (non-US #) */
        0x0C, 0x0D, 0x1A, 0x1B, 0x2B, 0x2B,
        /* 0x33 ; 0x34 ' 0x35 ` 0x36 , 0x37 . 0x38 / 0x39 CapsLock */
        0x27, 0x28, 0x29, 0x33, 0x34, 0x35, 0x3A,
    };
    if (usage >= 0x3Au) return 0;
    return map[usage];
}

/* HID boot-keyboard modifier byte -> the PS/2-style modifier bitfield that
 * keyboard_decode.c speaks (bit0 Shift, bit1 Ctrl, bit2 Alt, bit3 GUI). The HID
 * modifier byte packs both sides: bit0 LCtrl,1 LShift,2 LAlt,3 LGui,4 RCtrl,
 * 5 RShift,6 RAlt,7 RGui. We OR the two sides together. Pure, host-tested. */
static inline uint32_t xhci_hid_mod_to_ps2(uint8_t m)
{
    uint32_t o = 0;
    if (m & 0x22u) o |= 1u;   /* LShift | RShift -> Shift */
    if (m & 0x11u) o |= 2u;   /* LCtrl  | RCtrl  -> Ctrl  */
    if (m & 0x44u) o |= 4u;   /* LAlt   | RAlt   -> Alt   */
    if (m & 0x88u) o |= 8u;   /* LGui   | RGui   -> GUI   */
    return o;
}

/* ---- HID boot mouse report -> the three push_gui_event(1,...) fields --------*/
/* Boot mouse report = [buttons, dx(int8), dy(int8)(, wheel(int8))]. The desktop
 * relative-mouse contract is push_gui_event(1, buttons&7, dx, dy|scroll<<16):
 * the consumer reads dx=+right and computes ny = cursor_y - dy (PS/2 Y-up), so
 * we NEGATE the HID dy (+down) to match; X and buttons already agree. Wheel is
 * sign-extended into the high 16 bits. Pure math, host-tested — the button-bit
 * decode QEMU's headless usb-mouse cannot inject over QMP is proven here. */
struct hid_mouse_evt { uint32_t buttons; uint32_t dx; uint32_t dy_scroll; };
static inline struct hid_mouse_evt xhci_hid_decode_mouse(const uint8_t *r, uint32_t ep_mps)
{
    int dy    = -(int)(int8_t)r[2];                    /* HID Y is +down -> flip */
    int wheel = (ep_mps >= 4u) ? (int8_t)r[3] : 0;     /* boot mouse may be 3 bytes */
    struct hid_mouse_evt e;
    e.buttons   = (uint32_t)(r[0] & 0x7u);
    e.dx        = (uint32_t)(uint8_t)(int8_t)r[1];
    e.dy_scroll = (uint32_t)(uint8_t)(int8_t)dy
                | ((uint32_t)(uint16_t)(int16_t)wheel << 16);
    return e;
}

/* Absolute pointer (VirtualBox "USB Tablet") report decode -> the SAME type-3
 * absolute event the VMMouse backdoor produces, so the desktop's seamless-cursor
 * path (init.c: absX/absY scaled to the framebuffer) is reused unchanged.
 *
 * VBox's tablet report is boot-free (no boot subclass) and fixed-layout, verified
 * against a raw report-byte dump on the wire (hid_decode_tablet serial log):
 *   r[0..3]=header (report-id + buttons, 0 at rest), r[4..5]=Y, r[6..7]=X
 *   (16-bit LE). X/Y logical range is 0..0x7FFF, so normalize to the 0..0xFFFF
 *   contract init.c scales from. HID button bit order already matches the PS/2
 *   order userspace expects (L/R/M = bits 0/1/2), so no remap.
 * ponytail: axis offsets confirmed empirically (r[4..5]=Y drove the working
 * vertical motion, r[6..7]=X was the missing horizontal axis); a full HID
 * report-descriptor parser is the upgrade only if a device presents absolute
 * axes in a different layout. */
struct hid_abs_evt { uint32_t buttons; uint32_t abs_x; uint32_t abs_y; int wheel; };
static inline struct hid_abs_evt xhci_hid_decode_tablet(const uint8_t *r)
{
    /* Confirmed on the wire (VBox usbtablet, 8-byte report, ep mps=8): the two
     * 16-bit LE axes sit at r[4..5] and r[6..7]; r[0..3] are a header (report-id
     * + buttons) that read 0 at rest. r[4..5] is the axis that already drove the
     * working vertical motion, so it is Y; the previously-unread r[6..7] is X
     * (its absence is why the cursor was pinned to the left edge). */
    uint32_t ry = (uint32_t)r[4] | ((uint32_t)r[5] << 8);
    uint32_t rx = (uint32_t)r[6] | ((uint32_t)r[7] << 8);
    /* Confirmed by controlled test: physical top-left -> raw (rx,ry) both small,
     * and the framebuffer origin is also top-left, so BOTH axes map straight
     * through with no mirror and no negate. (An earlier mirror on X double-
     * inverted it: top-left drove the cursor to the top-right.) */
    struct hid_abs_evt e;
    e.buttons = (uint32_t)(r[1] & 0x7u);
    /* 0..0x7FFF -> 0..0xFFFE (<<1); clamp guards a full-range (0..0xFFFF) device. */
    e.abs_x = rx >= 0x7FFFu ? 0xFFFFu : (rx << 1);
    e.abs_y = ry >= 0x7FFFu ? 0xFFFFu : (ry << 1);
    /* ponytail: wheel byte not yet located in this 8-byte layout (all axes fill
     * r[4..7]); report 0 rather than misread X-low as scroll. Locate it from a
     * real wheel event dump if scroll is ever needed here. */
    e.wheel = 0;
    return e;
}

/* ---- USB chapter-9 request / descriptor layout — pure, host-tested ---------*/
/* Standard device requests (bRequest). */
#define USB_REQ_SET_ADDRESS       5u
#define USB_REQ_GET_DESCRIPTOR    6u
#define USB_REQ_SET_CONFIGURATION 9u
/* Descriptor types (high byte of wValue on GET_DESCRIPTOR / bDescriptorType). */
#define USB_DT_DEVICE    1u
#define USB_DT_CONFIG    2u
#define USB_DT_INTERFACE 4u
#define USB_DT_ENDPOINT  5u
/* HID boot interface identity (interface descriptor class/subclass/protocol). */
#define USB_CLASS_HID          3u
#define USB_HID_SUBCLASS_BOOT  1u
#define USB_HID_PROTO_KEYBOARD 1u
#define USB_HID_PROTO_MOUSE    2u
/* Internal markers (not wire values): PROTO_ANY tells the finder below to match
 * any HID-class interface regardless of boot subclass/protocol; PROTO_TABLET
 * tags a bound absolute pointer so enumeration skips SET_PROTOCOL(boot) and
 * xhci_poll routes its reports through xhci_hid_decode_tablet. */
#define USB_HID_PROTO_ANY      0xFFu
#define USB_HID_PROTO_TABLET   0xFEu
/* HID class request: SET_PROTOCOL(0=boot,1=report) on the interface. */
#define USB_HID_REQ_SET_PROTOCOL 0x0Bu
#define USB_HID_BOOT_PROTOCOL    0u
/* bmRequestType bit7 = data-stage direction (1 = device->host). */
#define USB_DIR_IN 0x80u
/* Endpoint bmAttributes transfer type (bits 1:0); 3 = interrupt. */
#define USB_EP_XFER_INT 3u

/* The one HID endpoint enumeration cares about: the interrupt-IN endpoint of a
 * boot-protocol interface of the wanted class (keyboard or mouse). */
struct usb_hid_iface {
    uint8_t iface_num;   /* bInterfaceNumber (target of SET_PROTOCOL)      */
    uint8_t proto;       /* 1 = keyboard, 2 = mouse                        */
    uint8_t ep_addr;     /* bEndpointAddress incl. dir bit (0x81 etc.)     */
    uint8_t ep_num;      /* ep_addr & 0x0F                                 */
    uint16_t ep_mps;     /* wMaxPacketSize                                 */
    uint8_t ep_interval; /* bInterval (frames/microframes)                 */
};

/* Walk a configuration descriptor (the config header followed by its interface
 * and endpoint descriptors, `len` bytes) and fill *out with the first HID
 * boot-protocol interface whose bInterfaceProtocol == want_proto and its first
 * interrupt-IN endpoint. Pass want_proto == USB_HID_PROTO_ANY to match ANY
 * HID-class interface regardless of boot subclass/protocol (used to bind a
 * VBox USB tablet, which is boot-free). Returns 1 on success, 0 if not found.
 * Pure TLV walk over caller-provided bytes — host-tested, no device dependence. */
static inline int usb_find_hid_boot_ep(const uint8_t *cfg, uint32_t len,
                                       uint8_t want_proto, struct usb_hid_iface *out)
{
    uint32_t i = 0;
    int in_iface = 0;                 /* inside a matching boot interface?  */
    struct usb_hid_iface cur = {0,0,0,0,0,0};
    while (i + 2u <= len) {
        uint8_t blen = cfg[i];
        uint8_t btype = cfg[i + 1];
        if (blen < 2u || i + blen > len) break;   /* malformed -> stop */

        if (btype == USB_DT_INTERFACE && blen >= 9u) {
            uint8_t icls  = cfg[i + 5];
            uint8_t isub  = cfg[i + 6];
            uint8_t iproto = cfg[i + 7];
            in_iface = (icls == USB_CLASS_HID &&
                        (want_proto == USB_HID_PROTO_ANY ||
                         (isub == USB_HID_SUBCLASS_BOOT && iproto == want_proto)));
            if (in_iface) {
                cur.iface_num = cfg[i + 2];
                cur.proto = iproto;
            }
        } else if (btype == USB_DT_ENDPOINT && blen >= 7u && in_iface) {
            uint8_t addr = cfg[i + 2];
            uint8_t attr = cfg[i + 3];
            if ((addr & 0x80u) && (attr & 0x3u) == USB_EP_XFER_INT) {
                cur.ep_addr = addr;
                cur.ep_num = addr & 0x0Fu;
                cur.ep_mps = (uint16_t)(cfg[i + 4] | (cfg[i + 5] << 8));
                cur.ep_interval = cfg[i + 6];
                *out = cur;
                return 1;
            }
        }
        i += blen;
    }
    return 0;
}

/* ---- mechanism (xhci.c, QEMU/VirtualBox — real MMIO + DMA) -----------------*/

/* Detect the xHCI controller on PCI, map its BAR, reset it, build the DCBAA +
 * command/event rings + scratchpad, and start it. Runs once at boot in the
 * interrupts-masked window. Returns 0 on success, negative on failure (no
 * controller, bad BAR, reset/start timeout). Safe to call when absent. */
int xhci_init(void);

/* Drain the event ring for completed HID interrupt-IN transfers and push the
 * decoded keyboard/mouse reports into the gui_event ring. No-op until the
 * controller is up. Called from the BSP timer tick (no xHCI interrupt). */
void xhci_poll(void);

#endif /* BUDDY_XHCI_H */
