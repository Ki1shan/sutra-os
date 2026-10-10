#include <assert.h>
#include <stdio.h>
#include "../../kernel/drivers/pcnet.h"

int main(void)
{
    assert(pcnet_desc_length(60) == (uint16_t)(0u - 60u));
    assert(pcnet_desc_length(1536) == (uint16_t)(0u - 1536u));
    assert(pcnet_rx_owned(0x8000));
    assert(!pcnet_rx_owned(0));
    assert(pcnet_rx_complete(0x8300));
    assert(!pcnet_rx_complete(0x8000));
    assert(pcnet_ring_next(0, PCNET_RX_COUNT) == 1);
    assert(pcnet_ring_next(15, PCNET_RX_COUNT) == 0);
    puts("test_pcnet: PASS");
    return 0;
}
