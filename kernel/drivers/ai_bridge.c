/*
 * kernel/drivers/ai_bridge.c — see ai_bridge.h.
 *
 * 16550 COM2, polled, same textbook init as serial.c's COM1. The only
 * interesting parts are the presence probe (an absent ISA port lies: it reads
 * 0xFF, i.e. "ready" forever) and the fact that framing is delegated wholesale
 * to ai_frame.c, which is host-tested under ASan. Nothing here interprets a
 * frame's contents.
 */

#include "ai_bridge.h"
#include "ai_frame.h"
#include "../arch/x86_64/cpu/io.h"
#include "../include/spinlock.h"

#define COM2_PORT   0x2F8

#define UART_RBR    0       /* read: receive buffer                            */
#define UART_THR    0       /* write: transmit holding                         */
#define UART_IER    1
#define UART_FCR    2
#define UART_LCR    3
#define UART_MCR    4
#define UART_LSR    5
#define UART_SCR    7       /* scratch: a real 16550 stores a byte here        */

#define LSR_DATA_READY  0x01
#define LSR_THR_EMPTY   0x20
#define LSR_TX_EMPTY    0x40

#define MCR_NORMAL      0x0B    /* DTR|RTS|OUT2                                */
#define MCR_LOOPBACK    0x1E    /* RTS|OUT1|OUT2|LOOP                          */

/*
 * A wedged or emulated-but-stalled UART must not hang a syscall forever, so
 * every poll is bounded. These are spin counts, not times: generous enough that
 * a working 38400-baud port never hits them (one character is ~260us; at a few
 * ns per inb this is many milliseconds), small enough to be a blip if it does.
 */
#define TX_SPIN_MAX     2000000u
#define RX_BYTE_BUDGET  AIF_FRAME_MAX   /* bytes drained per recv() call       */

/*
 * One lock for the whole port. Both directions share it because both touch the
 * same UART registers, and because a frame must reach the wire contiguously:
 * two CPUs writing two frames byte-interleaved would produce a stream that
 * resyncs into garbage on the host side. Leaf lock — nothing is called inside
 * the section except inb/outb and the pure framer.
 */
static spinlock_t ai_lock = SPINLOCK_INIT;
static ai_framer_t g_framer;
static int g_present;
static int g_probed;

static int tx_ready(void)
{
    return inb(COM2_PORT + UART_LSR) & LSR_THR_EMPTY;
}

static int rx_ready(void)
{
    return inb(COM2_PORT + UART_LSR) & LSR_DATA_READY;
}

/*
 * Two independent questions, both required.
 *
 * 1. Does anything remember a byte? The scratch register exists only on a real
 *    (or emulated) 16550. An unbacked port drops the write and reads back 0xFF.
 *    Two different patterns, so a bus that happens to float to one of them still
 *    fails the other.
 * 2. Does the transmit path actually loop back to the receive path? MCR
 *    loopback wires THR to RBR inside the UART, so this exercises the registers
 *    the driver really uses. On an absent port LSR's data-ready bit is stuck at
 *    1 and RBR reads 0xFF, so this terminates immediately and fails — it cannot
 *    hang.
 */
static int probe_uart(void)
{
    static const uint8_t pat[2] = { 0xAE, 0x55 };
    uint8_t saved_scr = inb(COM2_PORT + UART_SCR);

    for (uint32_t i = 0; i < 2u; i++) {
        outb(COM2_PORT + UART_SCR, pat[i]);
        if (inb(COM2_PORT + UART_SCR) != pat[i]) { return 0; }
    }
    outb(COM2_PORT + UART_SCR, saved_scr);

    outb(COM2_PORT + UART_MCR, MCR_LOOPBACK);
    /* Drain anything the loopback switch left sitting in the receiver. */
    for (uint32_t i = 0; i < 16u && rx_ready(); i++) { (void)inb(COM2_PORT + UART_RBR); }

    outb(COM2_PORT + UART_THR, 0xAE);
    uint32_t spin = 0;
    while (!rx_ready() && spin < 100000u) { spin++; }
    uint8_t echoed = inb(COM2_PORT + UART_RBR);

    outb(COM2_PORT + UART_MCR, MCR_NORMAL);
    return echoed == 0xAE;
}

void ai_bridge_init(void)
{
    uint64_t flags = spin_lock_irqsave(&ai_lock);
    if (g_probed) { spin_unlock_irqrestore(&ai_lock, flags); return; }
    g_probed = 1;

    /* Same sequence as serial_init(), on the other port: interrupts off, 38400
     * 8N1, FIFO on. Interrupts stay off for the life of the driver — this is a
     * polled driver by design (see ai_bridge.h). */
    outb(COM2_PORT + UART_IER, 0x00);
    outb(COM2_PORT + UART_LCR, 0x80);
    outb(COM2_PORT + 0,        0x03);
    outb(COM2_PORT + UART_IER, 0x00);
    outb(COM2_PORT + UART_LCR, 0x03);
    outb(COM2_PORT + UART_FCR, 0xC7);
    outb(COM2_PORT + UART_MCR, MCR_NORMAL);

    g_present = probe_uart();
    ai_framer_reset(&g_framer);
    spin_unlock_irqrestore(&ai_lock, flags);
}

int ai_bridge_present(void)
{
    return g_present;
}

int32_t ai_bridge_send(const uint8_t *buf, uint32_t len)
{
    if (!g_present) { return -1; }
    if (!buf) { return -1; }

    uint32_t sent = 0;
    uint64_t flags = spin_lock_irqsave(&ai_lock);
    while (sent < len) {
        uint32_t spin = 0;
        while (!tx_ready() && spin < TX_SPIN_MAX) { spin++; }
        if (spin >= TX_SPIN_MAX) { break; }   /* short write, reported honestly */
        outb(COM2_PORT + UART_THR, buf[sent]);
        outb(0x80, 0); /* I/O delay to pace VirtualBox UART emulation */
        sent++;
    }
    /*
     * A successful write means the complete frame reached the UART, not just
     * its FIFO.  VirtualBox's TCP serial backend can otherwise observe the
     * next frame while the previous FIFO contents are still in flight and
     * lose an early native TOKEN/DONE packet.  TEMT is bounded so a wedged
     * emulated UART still reports the short transport honestly.
     */
    if (sent == len) {
        uint32_t drain = 0;
        while (!(inb(COM2_PORT + UART_LSR) & LSR_TX_EMPTY) &&
               drain < TX_SPIN_MAX) { drain++; }
    }
    spin_unlock_irqrestore(&ai_lock, flags);
    return (int32_t)sent;
}

int32_t ai_bridge_recv(uint8_t *out, uint32_t out_cap)
{
    if (!g_present) { return -1; }
    if (!out) { return -1; }

    int32_t ret = 0;
    uint64_t flags = spin_lock_irqsave(&ai_lock);
    for (uint32_t i = 0; i < RX_BYTE_BUDGET; i++) {
        if (!rx_ready()) { break; }
        uint8_t b = inb(COM2_PORT + UART_RBR);
        if (ai_framer_feed(&g_framer, b) != AIF_FRAME) { continue; }

        uint32_t flen = ai_framer_len(&g_framer);
        if (flen > out_cap) {
            /* The caller cannot hold it. Drop it rather than truncate: a
             * truncated frame would fail CRC in ring 3 and look like line
             * corruption, hiding a plain buffer-size bug. */
            ai_framer_reset(&g_framer);
            ret = -2;
            break;
        }
        for (uint32_t j = 0; j < flen; j++) { out[j] = g_framer.buf[j]; }
        ai_framer_reset(&g_framer);
        ret = (int32_t)flen;
        break;
    }
    spin_unlock_irqrestore(&ai_lock, flags);
    return ret;
}

void ai_bridge_stats(uint32_t *frames, uint32_t *dropped)
{
    uint64_t flags = spin_lock_irqsave(&ai_lock);
    if (frames)  { *frames  = g_framer.frames; }
    if (dropped) { *dropped = g_framer.dropped; }
    spin_unlock_irqrestore(&ai_lock, flags);
}
