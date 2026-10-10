#include <stdio.h>
#include <stdint.h>
#include "../../kernel/net/socket.h"

/* socket.c logs DNS replies over the serial console; no-op those on the host so
 * the link resolves (same stub convention as test_timer_preempt.c). */
void serial_write(const char *msg) { (void)msg; }
void serial_write_dec64(uint64_t val) { (void)val; }

static uint8_t sent[1600];
static uint16_t sent_len;
static int tx(const void *p, uint16_t n)
{
    const uint8_t *b = p;
    for (uint16_t i = 0; i < n; i++) sent[i] = b[i];
    sent_len = n;
    return 0;
}
static int rx(uint8_t *p, uint16_t cap, uint16_t *n)
{ (void)p; (void)cap; (void)n; return 0; }

int main(void)
{
    struct netif iface = { "mock", {1,2,3,4,5,6}, tx, rx, 1 };
    struct net_ipv4_config cfg;
    uint8_t gw[6] = {6,5,4,3,2,1};
    net_ipv4_config_static(&cfg);
    if (net_socket_attach(&iface, &cfg, gw) != 0) return 1;
    int fd = net_socket_open();
    if (fd < 0 || net_socket_open() < 0 || net_socket_open() < 0 ||
        net_socket_open() < 0 || net_socket_open() >= 0) return 2;
    if (net_socket_connect(fd, net_ipv4(10,0,2,3), 80, 7) != 0 ||
        sent_len != ETH_HDR_LEN + IPV4_HDR_LEN + NET_TCP_HDR_LEN ||
        net_eth_ethertype(sent) != ETHERTYPE_IPV4) return 3;
    if (net_socket_send(fd, (const uint8_t *)"x", 1) >= 0) return 4;
    if (net_socket_send(fd, (const uint8_t *)"x", NET_TCP_MSS + 1u) >= 0) return 5;
    puts("network socket tests passed");
    return 0;
}
