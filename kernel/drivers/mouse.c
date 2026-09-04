#include "mouse.h"
#include "../arch/x86_64/cpu/io.h"
#include "../arch/x86_64/cpu/idt.h"
#include "../arch/x86_64/cpu/ioapic.h"
#include "../arch/x86_64/cpu/lapic.h"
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

static uint8_t mouse_cycle = 0;
static uint8_t mouse_byte[3];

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
volatile int event_head = 0;
volatile int event_tail = 0;

void push_gui_event(uint32_t type, uint32_t d1, uint32_t d2, uint32_t d3) {
    int next = (event_head + 1) % EVENT_RING_SIZE;
    if (next != event_tail) {
        event_ring[event_head].type = type;
        event_ring[event_head].data1 = d1;
        event_ring[event_head].data2 = d2;
        event_ring[event_head].data3 = d3;
        event_head = next;
    }
}

int sys_read_event(struct gui_event *ev) {
    if (event_head == event_tail) return 0; // Empty
    *ev = event_ring[event_tail];
    event_tail = (event_tail + 1) % EVENT_RING_SIZE;
    return 1;
}

__attribute__((interrupt))
static void mouse_isr(struct interrupt_frame *frame) {
    (void)frame;
    uint8_t status = inb(0x64);
    if (!(status & 1)) {
        lapic_eoi();
        return;
    }
    if (!(status & 0x20)) { // Not from mouse
        lapic_eoi();
        return;
    }
    
    uint8_t data = inb(0x60);
    mouse_byte[mouse_cycle++] = data;
    if (mouse_cycle == 3) {
        mouse_cycle = 0;
        uint32_t flags = mouse_byte[0];
        push_gui_event(1, flags, mouse_byte[1], mouse_byte[2]);
    }
    lapic_eoi();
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

    mouse_write(0xF6);
    mouse_read();
    mouse_write(0xF4);
    mouse_read();

    idt_install_irq_handler(12, (void *)mouse_isr); // Vector 44
    ioapic_route_irq(12, 32 + 12);
    serial_write("[mouse] PS/2 mouse initialized and routed.\n");
}
