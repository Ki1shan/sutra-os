#include <stdio.h>
#include <stdint.h>
#include "../../kernel/net/socket.h"

/* Phase 2 ownership tests: ring-3 socket fds must belong to the process that
 * opened them, a process must not see another's sockets, and a dead process
 * must not leak its slots. See kernel/net/socket.c — this exercises the pure
 * table logic on the host, no NIC required (same stub convention as
 * test_net_socket.c). */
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

    /* Owners are recorded at open time, per slot. */
    int a = net_socket_open_for(1);
    int b = net_socket_open_for(2);
    int c = net_socket_open_for(2);
    int d = net_socket_open_for(1);
    if (a < 0 || b < 0 || c < 0 || d < 0) return 2;
    if (a == b || b == c || c == d) return 3; /* distinct fds */
    if (net_socket_open_for(3) >= 0) return 4; /* table is full at 4 */
    if (net_socket_owner(a) != 1 || net_socket_owner(b) != 2 ||
        net_socket_owner(c) != 2 || net_socket_owner(d) != 1) return 5;

    /* Invalid fds read as unowned, never as someone's. */
    if (net_socket_owner(-1) != -1 || net_socket_owner(NET_SOCKET_MAX) != -1) return 6;

    /* release_all(2) frees exactly pid 2's two sockets, and nothing else. */
    net_socket_release_all(2);
    if (net_socket_owner(b) != -1 || net_socket_owner(c) != -1) return 7;
    if (net_socket_owner(a) != 1 || net_socket_owner(d) != 1) return 8;

    /* A freed slot is reusable by a new owner. */
    int e = net_socket_open_for(3);
    if (e < 0 || net_socket_owner(e) != 3) return 9;

    /* Release for a pid with no sockets is a no-op; explicit close clears the
     * owner so the slot cannot be operated on as if it were still owned. */
    net_socket_release_all(42);
    if (net_socket_owner(a) != 1) return 10;
    if (net_socket_close(a) != 0 || net_socket_owner(a) != -1) return 11;

    /* release_all(1) now closes only the remaining pid-1 socket (d). */
    net_socket_release_all(1);
    if (net_socket_owner(d) != -1 || net_socket_owner(e) != 3) return 12;

    puts("socket ownership tests passed");
    return 0;
}
