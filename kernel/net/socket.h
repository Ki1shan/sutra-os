#ifndef BUDDY_NET_SOCKET_H
#define BUDDY_NET_SOCKET_H

#include <stdint.h>
#include "netif.h"
#include "tcp.h"

#define NET_SOCKET_MAX 4u
#define NET_SOCKET_INVALID (-1)

/* A deliberately small, non-blocking kernel socket service. */
int net_socket_attach(struct netif *iface, const struct net_ipv4_config *cfg,
                      const uint8_t gateway_mac[6]);
int net_socket_open(void);
int net_socket_connect(int fd, uint32_t address, uint16_t port, uint32_t now);
int net_socket_send(int fd, const uint8_t *buf, uint16_t len);
int net_socket_recv(int fd, uint8_t *buf, uint16_t cap);
int net_socket_close(int fd);
void net_socket_poll(uint32_t now);
int net_dns_resolve(const char *name, uint32_t *address, uint32_t now);

#endif
