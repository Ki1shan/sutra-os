#ifndef BUDDY_PCNET_H
#define BUDDY_PCNET_H

#include <stdint.h>

#define PCNET_VENDOR 0x1022u
#define PCNET_DEVICE 0x2000u
#define PCNET_RX_COUNT 16u
#define PCNET_TX_COUNT 16u
#define PCNET_BUFFER_SIZE 1536u

/* Pure descriptor arithmetic and ownership helpers, covered by host tests. */
static inline uint16_t pcnet_desc_length(uint16_t bytes)
{
    return (uint16_t)(0u - (uint16_t)bytes);
}
static inline int pcnet_rx_owned(uint16_t status) { return (status & 0x8000u) != 0; }
static inline int pcnet_rx_complete(uint16_t status)
{
    return (status & 0x0300u) == 0x0300u;
}
static inline uint16_t pcnet_ring_next(uint16_t index, uint16_t count)
{
    return (uint16_t)((index + 1u) % count);
}

int pcnet_init(void);
int pcnet_present(void);
void pcnet_get_mac(uint8_t out[6]);
int pcnet_transmit(const void *frame, uint16_t len);
int pcnet_poll_receive(uint8_t *buf, uint16_t cap, uint16_t *out_len);

#endif
