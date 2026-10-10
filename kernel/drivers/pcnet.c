#include "pcnet.h"
#include "pci.h"
#include "serial.h"
#include "../arch/x86_64/cpu/io.h"
#include "../mm/pmm.h"

#define CSR0 0
#define CSR1 1
#define CSR2 2
#define CSR3 3
#define CSR4 4
#define CSR0_INIT 0x0001
#define CSR0_STRT 0x0002
#define CSR0_STOP 0x0004
#define CSR0_TDMD 0x0008
#define CSR0_TXON 0x0010
#define CSR0_RXON 0x0020
#define CSR0_IDON 0x0100
#define CSR0_TINT 0x0200
#define CSR0_RINT 0x0400
#define CSR0_ERR  0x8000
#define DESC_OWN  0x8000
#define DESC_STP  0x0200
#define DESC_ENP  0x0100

struct pcnet_desc {
    uint32_t addr;
    uint16_t length;
    uint16_t status;
    uint32_t misc;
    uint32_t reserved;
};

struct pcnet_init_block {
    uint16_t mode;
    uint16_t tlen_rlen;
    uint8_t  mac[6];
    uint16_t reserved2;
    uint32_t filter[2];
    uint32_t rx_ring;
    uint32_t tx_ring;
};

static struct pci_device g_dev;
static uint16_t g_io;
static int g_up;
static uint16_t g_rx_index;
static uint16_t g_tx_index;
static struct pcnet_init_block *g_init;
static struct pcnet_desc *g_rx_desc;
static struct pcnet_desc *g_tx_desc;
static uint8_t *g_rx_buf;
static uint8_t *g_tx_buf;
static uint32_t g_dma_phys;
static uint8_t g_mac[6];

static void rap(uint16_t reg) { outw((uint16_t)(g_io + 0x12), reg); }
static uint16_t csr_read(uint16_t reg) { rap(reg); return inw((uint16_t)(g_io + 0x10)); }
static void csr_write(uint16_t reg, uint16_t val) { rap(reg); outw((uint16_t)(g_io + 0x10), val); }
static void bcr20_write(uint16_t val)
{
    outw((uint16_t)(g_io + 0x12), 20);
    outw((uint16_t)(g_io + 0x16), val);
}
static void zero(void *p, uint32_t n) { volatile uint8_t *d = p; while (n--) *d++ = 0; }
static void copy(void *dst, const void *src, uint32_t n)
{
    volatile uint8_t *d = dst; const uint8_t *s = src;
    while (n--) *d++ = *s++;
}

int pcnet_init(void)
{
    g_up = 0;
    if (!pci_find_device(PCNET_VENDOR, PCNET_DEVICE, &g_dev))
        return -1;
    if (!pci_bar_is_io(g_dev.bar[0]))
        return -1;
    g_io = pci_bar_io_base(g_dev.bar[0]);
    pci_enable_bus_master_io(&g_dev);
    (void)inw((uint16_t)(g_io + 0x14)); /* reset before reading station address */

    void *phys = physical_pages_alloc_contiguous(16);
    if (!phys) return -2;
    g_dma_phys = (uint32_t)(uintptr_t)phys;
    uint8_t *base = (uint8_t *)pmm_phys_to_virt((uint64_t)(uintptr_t)phys);
    zero(base, 16u * 4096u);
    g_init = (struct pcnet_init_block *)base;
    g_rx_desc = (struct pcnet_desc *)(base + 64);
    g_tx_desc = (struct pcnet_desc *)(base + 320);
    g_rx_buf = base + 1024;
    g_tx_buf = g_rx_buf + PCNET_RX_COUNT * PCNET_BUFFER_SIZE;

    for (unsigned i = 0; i < 3; i++) {
        uint16_t word = csr_read((uint16_t)(12u + i));
        g_mac[i * 2u] = (uint8_t)word;
        g_mac[i * 2u + 1u] = (uint8_t)(word >> 8);
    }
    for (unsigned i = 0; i < 6; i++) g_init->mac[i] = g_mac[i];
    g_init->mode = 0;
    g_init->tlen_rlen = 0x4040; /* 16 TX and 16 RX descriptors */
    g_init->rx_ring = g_dma_phys + 64u;
    g_init->tx_ring = g_dma_phys + 320u;
    for (unsigned i = 0; i < PCNET_RX_COUNT; i++) {
        g_rx_desc[i].addr = g_dma_phys + 1024 + i * PCNET_BUFFER_SIZE;
        g_rx_desc[i].length = pcnet_desc_length(PCNET_BUFFER_SIZE);
        g_rx_desc[i].status = DESC_OWN;
    }
    for (unsigned i = 0; i < PCNET_TX_COUNT; i++) {
        g_tx_desc[i].addr = g_dma_phys + 1024 +
            PCNET_RX_COUNT * PCNET_BUFFER_SIZE + i * PCNET_BUFFER_SIZE;
        g_tx_desc[i].status = 0;
    }

    /* STOP also makes repeated runs deterministic. */
    bcr20_write(0x0102); /* SWSTYLE=2 with 32-bit software access enabled */
    csr_write(CSR0, CSR0_STOP);
    csr_write(CSR3, 0x0040); /* mask all interrupts while polling */
    csr_write(CSR1, (uint16_t)g_dma_phys);
    csr_write(CSR2, (uint16_t)(g_dma_phys >> 16));
    csr_write(CSR4, 0x0915); /* auto-pad short TX frames and enable sane polling */
    csr_write(CSR0, CSR0_INIT);
    for (uint32_t i = 0; i < 1000000u; i++)
        if (csr_read(CSR0) & CSR0_IDON) break;
    if (!(csr_read(CSR0) & CSR0_IDON)) return -3;
    csr_write(CSR0, CSR0_STRT);
    g_rx_index = 0; g_tx_index = 0; g_up = 1;
    serial_write("[net] PCI discovered 1022:2000 AMD Am79C970A PCnet\n");
    return 0;
}

int pcnet_present(void) { return g_up; }
void pcnet_get_mac(uint8_t out[6]) { for (unsigned i = 0; i < 6; i++) out[i] = g_mac[i]; }

int pcnet_transmit(const void *frame, uint16_t len)
{
    if (!g_up || len > PCNET_BUFFER_SIZE) return -1;
    struct pcnet_desc *d = &g_tx_desc[g_tx_index];
    volatile uint16_t *status = &d->status;
    if (*status & DESC_OWN) return -1;
    copy(g_tx_buf + g_tx_index * PCNET_BUFFER_SIZE, frame, len);
    d->length = pcnet_desc_length(len < 60 ? 60 : len);
    if (len < 60) zero(g_tx_buf + g_tx_index * PCNET_BUFFER_SIZE + len, 60 - len);
    d->misc = 0;
    *status = DESC_OWN | DESC_STP | DESC_ENP;
    csr_write(CSR0, CSR0_TDMD);
    for (uint32_t i = 0; i < 1000000u; i++) {
        uint16_t s = *status;
        if (!(s & DESC_OWN)) {
            g_tx_index = pcnet_ring_next(g_tx_index, PCNET_TX_COUNT);
            return (s & 0x4000u) ? -1 : 0;
        }
    }
    return -1;
}

int pcnet_poll_receive(uint8_t *buf, uint16_t cap, uint16_t *out_len)
{
    if (!g_up) return -1;
    struct pcnet_desc *d = &g_rx_desc[g_rx_index];
    if (d->status & DESC_OWN) return 0;
    uint16_t status = d->status;
    uint16_t len = (uint16_t)(d->misc & 0x0FFFu);
    if (!(status & DESC_STP) || !(status & DESC_ENP) || len < 4 || len - 4 > cap) {
        d->status = DESC_OWN; g_rx_index = pcnet_ring_next(g_rx_index, PCNET_RX_COUNT);
        return -1;
    }
    len = (uint16_t)(len - 4); /* discard Ethernet CRC */
    copy(buf, g_rx_buf + g_rx_index * PCNET_BUFFER_SIZE, len);
    *out_len = len;
    d->status = DESC_OWN;
    g_rx_index = pcnet_ring_next(g_rx_index, PCNET_RX_COUNT);
    return 1;
}
