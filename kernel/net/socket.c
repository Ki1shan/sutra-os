#include "socket.h"
#include "net.h"
#include "dns.h"
#include "../drivers/serial.h"

static struct netif *g_iface;
static struct net_ipv4_config g_cfg;
static uint8_t g_gateway[ETH_ALEN];
static struct net_tcp_socket g_sockets[NET_SOCKET_MAX];
static uint8_t g_used[NET_SOCKET_MAX];
/* Owner pid per slot (-1 = free or kernel-internal). Written by open_for /
 * release_all / close, read by net_socket_owner(). See socket.h for the
 * locking honesty note: this adds a lookup, not a new concurrency class. */
static int32_t g_owner[NET_SOCKET_MAX];
static uint16_t g_next_port = 49152;
static uint8_t g_frame[ETH_HDR_LEN + IPV4_HDR_LEN + NET_TCP_HDR_LEN + NET_TCP_MSS];

static int valid_fd(int fd) { return fd >= 0 && fd < (int)NET_SOCKET_MAX && g_used[fd]; }

int net_socket_attach(struct netif *iface, const struct net_ipv4_config *cfg,
                      const uint8_t gateway_mac[6])
{
    if (!iface || !iface->up || !iface->transmit || !iface->poll_receive ||
        !cfg || !cfg->valid || !gateway_mac) return -1;
    g_iface = iface; g_cfg = *cfg; net_mac_copy(g_gateway, gateway_mac);
    for (unsigned i = 0; i < NET_SOCKET_MAX; i++) {
        g_used[i] = 0; g_owner[i] = -1; net_tcp_init(&g_sockets[i]);
    }
    return 0;
}

int net_socket_open(void)
{
    return net_socket_open_for(-1);
}

int net_socket_open_for(int32_t owner_pid)
{
    if (!g_iface) return -1;
    for (unsigned i = 0; i < NET_SOCKET_MAX; i++)
        if (!g_used[i]) {
            g_used[i] = 1; g_owner[i] = owner_pid;
            net_tcp_init(&g_sockets[i]); return (int)i;
        }
    return -1;
}

int32_t net_socket_owner(int fd)
{
    if (!valid_fd(fd)) return -1;
    return g_owner[fd];
}

void net_socket_release_all(int32_t owner_pid)
{
    for (int fd = 0; fd < (int)NET_SOCKET_MAX; fd++)
        if (g_used[fd] && g_owner[fd] == owner_pid)
            net_socket_close(fd);
}

int net_socket_connect(int fd, uint32_t address, uint16_t port, uint32_t now)
{
    struct net_tcp_segment seg;
    struct net_tcp_socket *s;
    uint8_t *ip, *tcp;
    uint16_t len;
    if (!valid_fd(fd) || !g_iface) return -1;
    s = &g_sockets[fd];
    if (s->state == NET_TCP_ESTABLISHED) return 1;
    if (s->state == NET_TCP_SYN_SENT) return 0;
    if (net_tcp_connect(s, g_cfg.address, g_next_port++, address, port,
                        now ^ (uint32_t)(fd * 0x9e3779b9u), now) != 0) return -1;
    if (!net_tcp_syn(s, &seg)) return -1;
    ip = g_frame; /* transport frame is bounded by the protocol MSS */
    tcp = ip + ETH_HDR_LEN + IPV4_HDR_LEN;
    net_build_eth_header(ip, g_gateway, g_iface->mac, ETHERTYPE_IPV4);
    net_build_ipv4_header(ip + ETH_HDR_LEN, s->local_ip, s->remote_ip,
                          IPV4_PROTO_TCP, seg.len, (uint16_t)fd);
    for (len = 0; len < seg.len; len++) tcp[len] = seg.bytes[len];
    if (g_iface->transmit(ip, (uint16_t)(ETH_HDR_LEN + IPV4_HDR_LEN + seg.len)) != 0) return -1;
    return 0;
}

int net_socket_send(int fd, const uint8_t *buf, uint16_t len)
{
    struct net_tcp_segment seg;
    struct net_tcp_socket *s;
    uint8_t *frame = g_frame;
    if (!valid_fd(fd) || !buf || !g_iface) return -1;
    s = &g_sockets[fd];
    if (!net_tcp_send(s, buf, len, &seg)) return -1;
    net_build_eth_header(frame, g_gateway, g_iface->mac, ETHERTYPE_IPV4);
    net_build_ipv4_header(frame + ETH_HDR_LEN, s->local_ip, s->remote_ip,
                          IPV4_PROTO_TCP, seg.len, (uint16_t)fd);
    for (uint16_t i = 0; i < seg.len; i++)
        frame[ETH_HDR_LEN + IPV4_HDR_LEN + i] = seg.bytes[i];
    return g_iface->transmit(frame, (uint16_t)(ETH_HDR_LEN + IPV4_HDR_LEN + seg.len)) == 0
           ? (int)len : -1;
}

int net_socket_recv(int fd, uint8_t *buf, uint16_t cap)
{
    if (!valid_fd(fd) || !buf) return -1;
    return net_tcp_read(&g_sockets[fd], buf, cap);
}

int net_socket_close(int fd)
{
    if (!valid_fd(fd)) return -1;
    g_used[fd] = 0; g_owner[fd] = -1; net_tcp_init(&g_sockets[fd]); return 0;
}

void net_socket_poll(uint32_t now)
{
    uint8_t *frame = g_frame;
    uint16_t length;
    if (!g_iface) return;
    for (unsigned budget = 0; budget < 8; budget++) {
        if (g_iface->poll_receive(frame, (uint16_t)sizeof(g_frame), &length) != 1)
            break;
        if (length < ETH_HDR_LEN + IPV4_HDR_LEN + NET_TCP_HDR_LEN ||
            net_eth_ethertype(frame) != ETHERTYPE_IPV4) continue;
        uint32_t src, dst, off, plen;
        if (!net_parse_ipv4_any(frame + ETH_HDR_LEN, length - ETH_HDR_LEN,
                                IPV4_PROTO_TCP, &src, &dst, &off, &plen)) continue;
        for (int fd = 0; fd < (int)NET_SOCKET_MAX; fd++) {
            struct net_tcp_socket *s = &g_sockets[fd];
            struct net_tcp_segment response;
            if (!g_used[fd] || src != s->remote_ip || dst != s->local_ip ||
                net_rd16be(frame + ETH_HDR_LEN + off) != s->remote_port ||
                net_rd16be(frame + ETH_HDR_LEN + off + 2) != s->local_port) continue;
            int rc = net_tcp_input(s, frame + ETH_HDR_LEN + off, (uint16_t)plen,
                                   now, &response);
            if (rc == 1) {
                net_build_eth_header(frame, g_gateway, g_iface->mac, ETHERTYPE_IPV4);
                net_build_ipv4_header(frame + ETH_HDR_LEN, s->local_ip, s->remote_ip,
                                      IPV4_PROTO_TCP, response.len, (uint16_t)fd);
                for (uint16_t i = 0; i < response.len; i++)
                    frame[ETH_HDR_LEN + IPV4_HDR_LEN + i] = response.bytes[i];
                (void)g_iface->transmit(frame,
                    (uint16_t)(ETH_HDR_LEN + IPV4_HDR_LEN + response.len));
            }



            break;
        }

    }
    for (unsigned i = 0; i < NET_SOCKET_MAX; i++)
        if (g_used[i] && net_tcp_expired(&g_sockets[i], now) < 0) {
            g_used[i] = 0; g_owner[i] = -1;
        }
}

int net_dns_resolve(const char *name, uint32_t *address, uint32_t now)
            {
                uint16_t port = g_next_port++, id = (uint16_t)(now ^ port), qlen, length;
                if (!g_iface || !name || !address || !g_cfg.dns) return -1;
                qlen = net_dns_query(g_frame + ETH_HDR_LEN + IPV4_HDR_LEN + UDP_HDR_LEN,
                                     NET_DNS_MAX_PACKET, name, id);
                if (!qlen) return -1;
                net_build_eth_header(g_frame, g_gateway, g_iface->mac, ETHERTYPE_IPV4);
                net_build_ipv4_header(g_frame + ETH_HDR_LEN, g_cfg.address, g_cfg.dns,
                                      IPV4_PROTO_UDP, (uint16_t)(UDP_HDR_LEN + qlen), id);
                net_build_udp_header(g_frame + ETH_HDR_LEN + IPV4_HDR_LEN, port, 53, qlen);
                if (g_iface->transmit(g_frame, ETH_HDR_LEN + IPV4_HDR_LEN + UDP_HDR_LEN + qlen) != 0)
                    return -1;
                for (uint32_t budget = 0; budget < 2000000u; budget++) {
                    uint32_t src, dst, off, plen, uoff, uplen;
                    if (g_iface->poll_receive(g_frame, (uint16_t)sizeof(g_frame), &length) != 1)
                        continue;
                    if (length >= ETH_HDR_LEN + IPV4_HDR_LEN && net_eth_ethertype(g_frame) == ETHERTYPE_IPV4) {
                        if (net_parse_ipv4_any(g_frame + ETH_HDR_LEN, length - ETH_HDR_LEN, IPV4_PROTO_UDP, &src, &dst, &off, &plen)) {
                            if (net_parse_udp(g_frame + ETH_HDR_LEN + off, plen, 53, port, &uoff, &uplen)) {
                                serial_write("[dns] got UDP port 53 reply from src=");
                                serial_write_dec64(src);
                                serial_write(" to dst=");
                                serial_write_dec64(dst);
                                serial_write("\n");
                                if (src == g_cfg.dns && dst == g_cfg.address) {
                                    if (net_dns_parse_a(g_frame + ETH_HDR_LEN + off + uoff, (uint16_t)uplen, id, address, 0)) return 0;
                                    else {
                                        serial_write("[dns] parse A failed\n");
                                    }
                                }
                            }
                        }
                    }
                }
                return -1;
            }
