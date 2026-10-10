#ifndef BUDDY_NET_TCP_H
#define BUDDY_NET_TCP_H

#include <stdint.h>
#include "net.h"

/* Deliberately small, static TCP implementation.  It is intended for kernel
 * control-plane clients, not an unbounded userspace socket service. */
#define NET_TCP_MAX_SOCKETS 8u
#define NET_TCP_RX_CAP 4096u
#define NET_TCP_MSS 1460u
#define NET_TCP_RTO_TICKS 1000u
#define NET_TCP_MAX_RETRIES 5u
#define NET_TCP_HDR_LEN 20u
#define NET_TCP_FIN 0x01u
#define NET_TCP_SYN 0x02u
#define NET_TCP_RST 0x04u
#define NET_TCP_PSH 0x08u
#define NET_TCP_ACK 0x10u
#define IPV4_PROTO_TCP 6u

enum net_tcp_state {
    NET_TCP_CLOSED = 0, NET_TCP_SYN_SENT, NET_TCP_ESTABLISHED,
    NET_TCP_FIN_WAIT, NET_TCP_CLOSE_WAIT, NET_TCP_LAST_ACK
};

struct net_tcp_socket {
    enum net_tcp_state state;
    uint32_t local_ip, remote_ip, snd_nxt, snd_una, rcv_nxt;
    uint16_t local_port, remote_port;
    uint8_t rx[NET_TCP_RX_CAP];
    uint16_t rx_len;
    uint8_t retries;
    uint32_t deadline;
};

struct net_tcp_segment {
    uint8_t bytes[NET_TCP_HDR_LEN + NET_TCP_MSS];
    uint16_t len;
};

static inline void net_tcp_init(struct net_tcp_socket *s)
{
    unsigned i;
    s->state = NET_TCP_CLOSED; s->local_ip = s->remote_ip = 0;
    s->snd_nxt = s->snd_una = s->rcv_nxt = 0; s->local_port = s->remote_port = 0;
    s->rx_len = 0; s->retries = 0; s->deadline = 0;
    for (i = 0; i < NET_TCP_RX_CAP; i++) s->rx[i] = 0;
}

static inline uint16_t net_tcp_checksum(uint32_t src, uint32_t dst,
                                        const uint8_t *p, uint16_t len)
{
    uint32_t sum = (src >> 16) + (src & 0xffffu) + (dst >> 16) + (dst & 0xffffu)
                 + 6u + len;
    uint16_t i;
    for (i = 0; i + 1u < len; i += 2u) sum += net_rd16be(p + i);
    if (i < len) sum += (uint32_t)p[i] << 8;
    while (sum >> 16) sum = (sum & 0xffffu) + (sum >> 16);
    return (uint16_t)~sum;
}

static inline uint16_t net_tcp_build(struct net_tcp_socket *s, uint8_t flags,
                                     const uint8_t *data, uint16_t data_len,
                                     struct net_tcp_segment *out)
{
    uint8_t *p = out->bytes;
    if (data_len > NET_TCP_MSS) return 0;
    net_wr16be(p, s->local_port); net_wr16be(p + 2, s->remote_port);
    net_wr32be(p + 4, s->snd_nxt); net_wr32be(p + 8, s->rcv_nxt);
    p[12] = 0x50; p[13] = flags; net_wr16be(p + 14, (uint16_t)(NET_TCP_RX_CAP - s->rx_len));
    net_wr16be(p + 16, 0); net_wr16be(p + 18, 0);
    for (uint16_t i = 0; i < data_len; i++) p[NET_TCP_HDR_LEN + i] = data[i];
    net_wr16be(p + 16, net_tcp_checksum(s->local_ip, s->remote_ip, p,
                                         (uint16_t)(NET_TCP_HDR_LEN + data_len)));
    out->len = (uint16_t)(NET_TCP_HDR_LEN + data_len);
    return out->len;
}

/* Start a bounded active open.  The caller transmits the returned SYN. */
static inline int net_tcp_connect(struct net_tcp_socket *s, uint32_t local_ip,
                                  uint16_t local_port, uint32_t remote_ip,
                                  uint16_t remote_port, uint32_t isn, uint32_t now)
{
    if (s->state != NET_TCP_CLOSED || local_port == 0 || remote_port == 0) return -1;
    s->local_ip = local_ip; s->remote_ip = remote_ip; s->local_port = local_port;
    s->remote_port = remote_port; s->snd_nxt = isn + 1u; s->snd_una = isn;
    s->rcv_nxt = 0; s->rx_len = 0; s->retries = 0; s->deadline = now + NET_TCP_RTO_TICKS;
    s->state = NET_TCP_SYN_SENT; return 0;
}

static inline int net_tcp_syn(struct net_tcp_socket *s, struct net_tcp_segment *out)
{
    uint32_t save;
    if (s->state != NET_TCP_SYN_SENT) return 0;
    save = s->snd_nxt; s->snd_nxt--;
    if (!net_tcp_build(s, NET_TCP_SYN, 0, 0, out)) { s->snd_nxt = save; return 0; }
    s->snd_nxt = save; return 1;
}

/* Parse one TCP segment and produce at most one response segment.  Returns
 * 1 when a response is present, 0 for a valid segment needing no response,
 * and -1 for malformed/checksum/address/sequence failures. */
static inline int net_tcp_input(struct net_tcp_socket *s, const uint8_t *p,
                                uint16_t len, uint32_t now, struct net_tcp_segment *out)
{
    uint8_t flags, hlen; uint16_t pay; uint32_t seq, ack;
    (void)now;
    if (len < NET_TCP_HDR_LEN || s->state == NET_TCP_CLOSED) return -1;
    hlen = (uint8_t)((p[12] >> 4) * 4u);
    if (hlen < NET_TCP_HDR_LEN || hlen > len || net_rd16be(p) != s->remote_port ||
        net_rd16be(p + 2) != s->local_port ||
        net_tcp_checksum(s->remote_ip, s->local_ip, p, len) != 0) return -1;
    flags = p[13]; seq = net_rd32be(p + 4); ack = net_rd32be(p + 8);
    pay = (uint16_t)(len - hlen);
    if (flags & NET_TCP_RST) { s->state = NET_TCP_CLOSED; return 0; }
    if (s->state == NET_TCP_SYN_SENT) {
        if ((flags & (NET_TCP_SYN | NET_TCP_ACK)) != (NET_TCP_SYN | NET_TCP_ACK) ||
            ack != s->snd_nxt) return -1;
        s->rcv_nxt = seq + 1u; s->snd_una = ack; s->state = NET_TCP_ESTABLISHED;
        s->deadline = 0; return net_tcp_build(s, NET_TCP_ACK, 0, 0, out) ? 1 : -1;
    }

    if (!(flags & NET_TCP_ACK) || ack < s->snd_una || ack > s->snd_nxt ||
        seq != s->rcv_nxt) return -1;
    s->snd_una = ack;
    if (pay) {
        if ((uint32_t)s->rx_len + pay > NET_TCP_RX_CAP) return -1;
        for (uint16_t i = 0; i < pay; i++) s->rx[s->rx_len + i] = p[hlen + i];
        s->rx_len = (uint16_t)(s->rx_len + pay); s->rcv_nxt += pay;
    }
    if (flags & NET_TCP_FIN) { s->rcv_nxt++; s->state = NET_TCP_CLOSE_WAIT; }
    return net_tcp_build(s, NET_TCP_ACK, 0, 0, out) ? 1 : -1;
}

static inline int net_tcp_send(struct net_tcp_socket *s, const uint8_t *data,
                               uint16_t len, struct net_tcp_segment *out)
{
    if (s->state != NET_TCP_ESTABLISHED || len > NET_TCP_MSS) return 0;
    if (!net_tcp_build(s, NET_TCP_ACK | NET_TCP_PSH, data, len, out)) return 0;
    s->snd_nxt += len;
    return 1;
}

static inline void net_tcp_arm(struct net_tcp_socket *s, uint32_t now)
{
    s->deadline = now + NET_TCP_RTO_TICKS;
}

static inline int net_tcp_read(struct net_tcp_socket *s, uint8_t *out, uint16_t cap)
{
    uint16_t n = s->rx_len < cap ? s->rx_len : cap, i;
    for (i = 0; i < n; i++) out[i] = s->rx[i];
    for (; i < s->rx_len; i++) s->rx[i - n] = s->rx[i];
    s->rx_len = (uint16_t)(s->rx_len - n); return (int)n;
}

/* Retransmission policy is explicit and bounded; caller retransmits SYN/last
 * segment after this reports 1, and closes after NET_TCP_MAX_RETRIES. */
static inline int net_tcp_expired(struct net_tcp_socket *s, uint32_t now)
{
    if (s->state == NET_TCP_CLOSED || s->deadline == 0 || now < s->deadline) return 0;
    if (s->retries++ >= NET_TCP_MAX_RETRIES) { s->state = NET_TCP_CLOSED; return -1; }
    s->deadline = now + NET_TCP_RTO_TICKS; return 1;
}
#endif
