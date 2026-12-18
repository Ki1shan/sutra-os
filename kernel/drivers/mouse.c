#include "mouse.h"
#include "../arch/x86_64/cpu/io.h"
#include "../arch/x86_64/cpu/idt.h"
#include "../arch/x86_64/cpu/ioapic.h"
#include "../arch/x86_64/cpu/lapic.h"
#include "../core/spinlock.h"
#include "../ipc/channel.h"
#include <stdint.h>

extern void serial_write(const char *);
struct interrupt_frame {
    uint64_t ip;
    uint64_t cs;
    uint64_t flags;
    uint64_t sp;
    uint64_t ss;
};

extern void serial_write_dec64(uint64_t);

/* VirtualBox VMMDev absolute pointer (vbox_vmmdev.c). When the host accepted the
 * absolute-pointing handshake, these let the PS/2 IRQ emit TRUE absolute
 * positions instead of relative deltas — the fix for cursor drift/lag in VBox,
 * where the VMware backdoor below is absent. */
extern int vbox_vmmdev_host_cursor_active(void);
extern int vbox_vmmdev_read_abs(int32_t *x, int32_t *y);

static uint8_t mouse_cycle = 0;
static uint8_t mouse_packet_size = 3;
static uint8_t mouse_byte[4];
static uint32_t g_mouse_buttons;
static uint32_t g_vbox_last_x;
static uint32_t g_vbox_last_y;
static uint32_t g_vbox_last_buttons;
static int g_vbox_last_valid;

/* ---- VMware/QEMU VMMouse backdoor: ABSOLUTE pointer (guest<->host seamless) ----
 *
 * A relative PS/2 mouse can never be seamless: the host has to CAPTURE the pointer
 * because the guest only ever sees deltas, so the two cursors drift apart. The
 * VMware backdoor (QEMU's -device vmmouse, on by default on the pc machine) exposes
 * the host's ABSOLUTE pointer position (0..65535 on each axis) over I/O port 0x5658.
 * Read that and the guest cursor tracks the host cursor 1:1 with no capture — the
 * actual "mouse moves in and out of the window" behavior.
 *
 * All constants verified against QEMU hw/i386/vmmouse.c + vmport.c (not guessed):
 * EAX=magic in / return, ECX=command, EDX=port, EBX=arg. QEMU STILL raises the PS/2
 * IRQ12 to say "drain the queue" (its own code comment), so this rides the existing
 * IRQ path: on each IRQ we ack the PS/2 byte, then drain absolute packets from the
 * backdoor instead of decoding the (now meaningless) relative bytes.
 *
 * Detection is a real runtime probe (GETVERSION magic echo). If it fails — a plain
 * PS/2 mouse, a hypervisor without the backdoor — g_vmmouse_active stays 0 and the
 * ISR uses the original relative path unchanged. Nothing is faked: absolute mode is
 * advertised only when the device actually answered. */
#define VMM_MAGIC 0x564D5868u
#define VMM_PORT  0x5658u
#define VMM_CMD_GETVERSION 10u
#define VMM_CMD_DATA       39u
#define VMM_CMD_STATUS     40u
#define VMM_CMD_COMMAND    41u
#define VMM_SUB_ENABLE           0x45414552u  /* "RESA" — READ_ID / enable protocol */
#define VMM_SUB_REQUEST_ABSOLUTE 0x53424152u  /* "RABS" */
#define VMM_VERSION_ID     0x3442554Au
#define VMM_ERROR          0xFFFF0000u
#define VMM_LEFT_BUTTON    0x20u
#define VMM_RIGHT_BUTTON   0x10u
#define VMM_MIDDLE_BUTTON  0x08u

static int      g_vmmouse_active = 0;
static uint32_t g_vm_pkt_logged  = 0;  /* bounded serial evidence: first few packets */

/* One backdoor call. inl reads 32 bits from port 0x5658 (in DX); the emulator reads
 * the guest GPRs, dispatches on ECX after checking EAX==magic, and writes results
 * back into EAX/EBX/ECX/EDX — all four are captured. */
static inline void vmm_cmd(uint32_t cmd, uint32_t arg,
                           uint32_t *ra, uint32_t *rb, uint32_t *rc, uint32_t *rd) {
    uint32_t a, b, c, d;
    __asm__ __volatile__("inl %%dx, %%eax"
        : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
        : "a"(VMM_MAGIC), "b"(arg), "c"(cmd), "d"(VMM_PORT)
        : "memory");
    *ra = a; *rb = b; *rc = c; *rd = d;
}

static void vmm_request_absolute(void) {
    uint32_t a, b, c, d;
    vmm_cmd(VMM_CMD_COMMAND, VMM_SUB_REQUEST_ABSOLUTE, &a, &b, &c, &d);
}

/* Probe + enable absolute mode. Returns 1 iff the backdoor answered as VMMouse and
 * accepted absolute mode; 0 otherwise (caller keeps the relative PS/2 path). */
static int vmmouse_detect_enable(void) {
    uint32_t a, b, c, d;

    /* 1. GETVERSION: the device echoes MAGIC into EBX iff the backdoor is present.
     *    A machine without vmmouse returns EBX unchanged (our arg) / EAX all-ones. */
    vmm_cmd(VMM_CMD_GETVERSION, ~VMM_MAGIC, &a, &b, &c, &d);
    if (b != VMM_MAGIC || a == 0xFFFFFFFFu) {
        return 0;
    }

    /* 2. Enable the protocol (READ_ID), then read the ID word back and confirm it is
     *    the known VMMouse version. This is the honest "it's really there" gate. */
    vmm_cmd(VMM_CMD_COMMAND, VMM_SUB_ENABLE, &a, &b, &c, &d);
    vmm_cmd(VMM_CMD_STATUS, 0, &a, &b, &c, &d);
    if ((a & VMM_ERROR) == VMM_ERROR) {
        return 0;
    }
    vmm_cmd(VMM_CMD_DATA, 1, &a, &b, &c, &d);
    if (a != VMM_VERSION_ID) {
        return 0;
    }

    /* 3. Switch to absolute reporting. */
    vmm_request_absolute();
    return 1;
}

static void mouse_wait(uint8_t a_type) {
    uint32_t timeout = 100000;
    if (a_type == 0) { // Read
        while (timeout--) {
            if ((inb(0x64) & 1) == 1) return;
        }
    } else { // Write
        while (timeout--) {
            if ((inb(0x64) & 2) == 0) return;
        }
    }
}

static void mouse_write(uint8_t write) {
    mouse_wait(1);
    outb(0x64, 0xD4);
    mouse_wait(1);
    outb(0x60, write);
}

static uint8_t mouse_read(void) {
    mouse_wait(0);
    return inb(0x60);
}

// Global buffer for mouse and keyboard events (simplified for display server)
#define EVENT_RING_SIZE 256
struct gui_event {
    uint32_t type; // 1 = mouse, 2 = keyboard
    uint32_t data1;
    uint32_t data2;
    uint32_t data3;
};
struct gui_event event_ring[EVENT_RING_SIZE];
static int event_head = 0;
static int event_tail = 0;
static spinlock_t event_ring_lock = SPINLOCK_INIT;
static uint32_t g_input_trace_buttons;
static uint32_t g_input_trace_count;

static int push_gui_event_locked(uint32_t type, uint32_t d1, uint32_t d2,
                                 uint32_t d3) {
    if (type == 3 && (d3 >> 16) == 0 && event_head != event_tail) {
        int last = (event_head + EVENT_RING_SIZE - 1) % EVENT_RING_SIZE;
        if (event_ring[last].type == type &&
            event_ring[last].data1 == d1 &&
            (event_ring[last].data3 >> 16) == 0) {
            event_ring[last].data2 = d2;
            event_ring[last].data3 = d3;
            return 1;
        }
    }

    int next = (event_head + 1) % EVENT_RING_SIZE;
    if (next == event_tail) return 0;

    event_ring[event_head].type = type;
    event_ring[event_head].data1 = d1;
    event_ring[event_head].data2 = d2;
    event_ring[event_head].data3 = d3;
    event_head = next;
    return 1;
}

static int queue_gui_event(uint32_t type, uint32_t d1, uint32_t d2, uint32_t d3) {
    uint64_t flags = spin_lock_irqsave(&event_ring_lock);
    int pushed = push_gui_event_locked(type, d1, d2, d3);
    spin_unlock_irqrestore(&event_ring_lock, flags);
    return pushed;
}

void push_gui_event(uint32_t type, uint32_t d1, uint32_t d2, uint32_t d3) {
    (void)queue_gui_event(type, d1, d2, d3);
}

int sys_read_event(struct gui_event *ev) {
    uint64_t flags = spin_lock_irqsave(&event_ring_lock);
    if (event_head == event_tail) {
        spin_unlock_irqrestore(&event_ring_lock, flags);
        return 0;
    }
    struct gui_event delivered = event_ring[event_tail];
    *ev = delivered;
    event_tail = (event_tail + 1) % EVENT_RING_SIZE;
    int trace_buttons = 0;
    if ((delivered.type == 1 || delivered.type == 3) &&
        (delivered.data1 & 3u) != g_input_trace_buttons) {
        g_input_trace_buttons = delivered.data1 & 3u;
        if (g_input_trace_count < 16u) {
            g_input_trace_count++;
            trace_buttons = 1;
        }
    }
    spin_unlock_irqrestore(&event_ring_lock, flags);

    if (trace_buttons) {
        serial_write("[input] dequeued type=");
        serial_write_dec64(delivered.type);
        serial_write(" buttons=");
        serial_write_dec64(delivered.data1 & 3u);
        serial_write(" x/dx=");
        serial_write_dec64(delivered.data2);
        serial_write(" y/dy=");
        serial_write_dec64(delivered.data3 & 0xFFFFu);
        serial_write("\n");
    }
    return 1;
}

static void emit_vbox_absolute(uint32_t buttons, uint32_t x, uint32_t y,
                               int32_t scroll_z)
{
    x &= 0xFFFFu;
    y &= 0xFFFFu;
    uint64_t flags = spin_lock_irqsave(&event_ring_lock);
    if (g_vbox_last_valid && x == g_vbox_last_x && y == g_vbox_last_y &&
        buttons == g_vbox_last_buttons && scroll_z == 0) {
        spin_unlock_irqrestore(&event_ring_lock, flags);
        return;
    }

    int pushed = push_gui_event_locked(
        3, buttons, x,
        y | ((uint32_t)(uint16_t)(int16_t)scroll_z << 16));
    if (pushed) {
        g_vbox_last_x = x;
        g_vbox_last_y = y;
        g_vbox_last_buttons = buttons;
        g_vbox_last_valid = 1;
    }

    int log_packet = pushed && g_vm_pkt_logged < 3u;
    if (log_packet) g_vm_pkt_logged++;
    spin_unlock_irqrestore(&event_ring_lock, flags);

    if (log_packet) {
        serial_write("[vmmdev] abs packet x=");
        serial_write_dec64(x);
        serial_write(" y=");
        serial_write_dec64(y);
        serial_write(" buttons=");
        serial_write_dec64(buttons);
        serial_write("\n");
    }
}

/* Polling keeps the guest cursor synchronized even when VBox changes its
 * absolute pointer without producing a legacy PS/2 motion interrupt. */
void mouse_poll_absolute(void)
{
    int32_t x, y;
    if (!vbox_vmmdev_read_abs(&x, &y)) {
        if (!vbox_vmmdev_host_cursor_active()) {
            uint64_t flags = spin_lock_irqsave(&event_ring_lock);
            g_vbox_last_valid = 0;
            spin_unlock_irqrestore(&event_ring_lock, flags);
        }
        return;
    }
    emit_vbox_absolute(g_mouse_buttons, (uint32_t)x, (uint32_t)y, 0);
}

__attribute__((interrupt))
static void mouse_isr(struct interrupt_frame *frame) {
    (void)frame;
    uint8_t status = inb(0x64);
    if (!(status & 1)) {
        extern void lapic_eoi(void); lapic_eoi(); extern void pic_send_eoi(int); pic_send_eoi(12);
        return;
    }
    if (!(status & 0x20)) { // Not from mouse
        extern void lapic_eoi(void); lapic_eoi(); extern void pic_send_eoi(int); pic_send_eoi(12);
        return;
    }
    
    uint8_t data = inb(0x60);

    if (g_vmmouse_active) {
        /* Absolute path. QEMU still raises IRQ12 (and hands us a PS/2 byte, just
         * consumed above) purely as a "drain the queue" nudge. The byte itself is
         * not a relative packet in absolute mode, so we ignore it and pull absolute
         * packets from the backdoor queue instead. */
        uint32_t st_a, st_b, st_c, st_d;
        vmm_cmd(VMM_CMD_STATUS, 0, &st_a, &st_b, &st_c, &st_d);
        if ((st_a & VMM_ERROR) == VMM_ERROR) {
            /* Queue errored: re-request absolute and bail this IRQ (fail loud path
             * would spam; a re-request is the documented recovery). */
            vmm_request_absolute();
            extern void lapic_eoi(void); lapic_eoi(); extern void pic_send_eoi(int); pic_send_eoi(12);
            return;
        }
        uint32_t words = st_a & 0xFFFFu;   /* dwords queued; a packet is 4 */
        while (words >= 4u) {
            uint32_t pa, px, py, pz;       /* EAX=flags, EBX=x, ECX=y, EDX=z */
            vmm_cmd(VMM_CMD_DATA, 4, &pa, &px, &py, &pz);
            words -= 4u;

            /* Translate VMMouse button bits -> the PS/2 bit order userspace already
             * decodes (bit0=left, bit1=right, bit2=middle), so the consumer's button
             * handling is unchanged; only position becomes absolute. */
            uint32_t ps2_flags = 0;
            if (pa & VMM_LEFT_BUTTON)   ps2_flags |= 0x1u;
            if (pa & VMM_RIGHT_BUTTON)  ps2_flags |= 0x2u;
            if (pa & VMM_MIDDLE_BUTTON) ps2_flags |= 0x4u;

            int32_t z = (int8_t)(uint8_t)(pz & 0xFFu);
            /* type 3 = ABSOLUTE mouse: data1=buttons(PS/2 order), data2=absX(0..65535),
             * data3=absY(low16) | (scrollZ<<16). Userspace scales X/Y to the
             * framebuffer, so the guest cursor tracks the host cursor 1:1. */
            push_gui_event(3, ps2_flags, px & 0xFFFFu,
                           (py & 0xFFFFu) | ((uint32_t)(uint16_t)(int16_t)z << 16));

            /* Bounded serial evidence (first 3 packets only): proves absolute
             * coordinates really arrive from the host, without flooding the log. */
            if (g_vm_pkt_logged < 3u) {
                g_vm_pkt_logged++;
                serial_write("[vmmouse] abs packet x=");
                serial_write_dec64(px & 0xFFFFu);
                serial_write(" y=");
                serial_write_dec64(py & 0xFFFFu);
                serial_write(" buttons=");
                serial_write_dec64(ps2_flags);
                serial_write("\n");
            }
        }
        extern void lapic_eoi(void); lapic_eoi(); extern void pic_send_eoi(int); pic_send_eoi(12);
        return;
    }

    /* No VMware backdoor here. Assemble the PS/2 packet (buttons live in byte 0,
     * and VirtualBox keeps streaming these packets on motion), then branch:
     *   - VirtualBox w/ absolute pointing: BUTTONS from this packet + true
     *     POSITION from VMMDev -> emit the same type-3 absolute event the VMMouse
     *     consumer already handles, so the guest cursor tracks the host 1:1
     *     (fixes the drift/lag — the host was drawing the cursor while the guest
     *     still rode relative deltas).
     *   - otherwise: the original relative type-1 event.
     * ponytail: triggered off the PS/2 IRQ because VBox still streams packets on
     * motion; if a future host stops that, route the VMMDev event IRQ
     * (VMMDEV_EVENT_MOUSE_POSITION_CHANGED, BIT 9) instead. */
    mouse_byte[mouse_cycle++] = data;
    if (mouse_cycle == mouse_packet_size) {
        mouse_cycle = 0;
        uint32_t flags = mouse_byte[0];
        int32_t scroll_z = (mouse_packet_size == 4) ? (int8_t)mouse_byte[3] : 0;
        g_mouse_buttons = flags & 0x7u;
        int32_t ax = 0, ay = 0;
        if (vbox_vmmdev_host_cursor_active() && vbox_vmmdev_read_abs(&ax, &ay)) {
            emit_vbox_absolute(g_mouse_buttons, (uint32_t)ax, (uint32_t)ay,
                               scroll_z);
        } else {
            push_gui_event(1, flags, mouse_byte[1], mouse_byte[2] |
                           ((uint32_t)(uint16_t)(int16_t)scroll_z << 16));
        }
    }
    extern void lapic_eoi(void); lapic_eoi(); extern void pic_send_eoi(int); pic_send_eoi(12);
}

void mouse_init(void) {
    serial_write("[mouse] Initializing PS/2 mouse...\n");
    mouse_wait(1);
    outb(0x64, 0xA8);

    mouse_wait(1);
    outb(0x64, 0x20);
    mouse_wait(0);
    uint8_t status = inb(0x60);
    status |= 2;
    status &= ~0x20;
    mouse_wait(1);
    outb(0x64, 0x60);
    mouse_wait(1);
    outb(0x60, status);

    mouse_write(0xF6); // Set defaults
    mouse_read();
    
    // IntelliMouse Magic Sequence
    mouse_write(0xF3); mouse_read(); mouse_write(200); mouse_read();
    mouse_write(0xF3); mouse_read(); mouse_write(100); mouse_read();
    mouse_write(0xF3); mouse_read(); mouse_write(80);  mouse_read();
    
    // Get Device ID
    mouse_write(0xF2); mouse_read(); 
    uint8_t id = mouse_read(); 
    if (id == 3 || id == 4) { mouse_packet_size = 4; serial_write("[mouse] IntelliMouse scrolling enabled.\n"); }
    else { mouse_packet_size = 3; }

    mouse_write(0xF4); // Enable packet streaming
    mouse_read();

    idt_install_irq_handler(12, (void *)mouse_isr); // Vector 44
    ioapic_route_irq(12, 32 + 12);
    extern void pic_unmask_irq(uint8_t);
    extern int ioapic_active(void);
    /* Enable IRQ12 on ONE controller only — see keyboard_init: unmasking the PIC
     * line while the IOAPIC also routes it double-delivers every mouse packet. */
    if (!ioapic_active())
        pic_unmask_irq(12);
    serial_write("[mouse] PS/2 mouse initialized and routed.\n");

    /* Try to upgrade to the VMware/QEMU backdoor absolute pointer. On success the
     * IRQ12 path (already routed above) switches to draining absolute packets, giving
     * seamless guest<->host tracking. On failure we silently keep relative PS/2. */
    if (vmmouse_detect_enable()) {
        g_vmmouse_active = 1;
        serial_write("[mouse] VMMouse absolute pointer active (seamless guest<->host).\n");
    } else {
        serial_write("[mouse] VMMouse not present; using relative PS/2.\n");
    }
}
