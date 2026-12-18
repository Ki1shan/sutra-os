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

/* v0.8 Phase 2: socket ownership.
 *
 * The socket table is a kernel-global fixed array, so an fd handed to ring 3
 * is only safe if the kernel remembers WHICH process it was handed to.
 * net_socket_open() keeps its old signature (owner -1, "kernel-internal") so
 * host tests and in-kernel callers are untouched; ring-3 entry via sys_socket
 * uses net_socket_open_for() with the caller's pid, and every subsequent
 * socket syscall is checked against net_socket_owner() before it may act.
 *
 * Locking note, stated honestly: this follows the file's existing convention —
 * the whole socket service is currently driven from the syscall/yield path and
 * assumes no two CPUs race the table. Ownership adds no new concurrency class;
 * it only adds a lookup. */
int net_socket_open_for(int32_t owner_pid);
/* Owner pid of an in-use socket, or -1 for a free/invalid/unowned fd. */
int32_t net_socket_owner(int fd);
/* Close every socket owned by pid. Idempotent; called on process exit and reap
 * so a dead or dying process cannot leak the 4 global slots forever. */
void net_socket_release_all(int32_t owner_pid);

int net_socket_connect(int fd, uint32_t address, uint16_t port, uint32_t now);
int net_socket_send(int fd, const uint8_t *buf, uint16_t len);
int net_socket_recv(int fd, uint8_t *buf, uint16_t cap);
int net_socket_close(int fd);
void net_socket_poll(uint32_t now);
int net_dns_resolve(const char *name, uint32_t *address, uint32_t now);

#endif
