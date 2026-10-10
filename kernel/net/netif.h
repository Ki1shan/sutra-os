#ifndef BUDDY_NETIF_H
#define BUDDY_NETIF_H

#include <stdint.h>
#include "net.h"

struct netif {
    const char *name;
    uint8_t mac[ETH_ALEN];
    int (*transmit)(const void *, uint16_t);
    int (*poll_receive)(uint8_t *, uint16_t, uint16_t *);
    int up;
};

/* Selects the first supported backend without exposing its driver ABI. */
int netif_init(struct netif *iface);

#endif
