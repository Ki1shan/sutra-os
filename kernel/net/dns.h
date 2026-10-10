#ifndef BUDDY_NET_DNS_H
#define BUDDY_NET_DNS_H
#include <stdint.h>
#include "net.h"

#define NET_DNS_MAX_NAME 255u
#define NET_DNS_MAX_PACKET 512u
#define NET_DNS_MAX_LABEL 63u

/* Build a bounded, recursion-free DNS A query. Returns zero on invalid name. */
static inline uint16_t net_dns_query(uint8_t *out, uint16_t cap, const char *name,
                                     uint16_t id)
{
    uint16_t n = 13, label_start = 12, i = 0; uint8_t count = 0;
    if (cap < 17 || !name || !name[0]) return 0;
    net_wr16be(out, id); net_wr16be(out + 2, 0x0100); net_wr16be(out + 4, 1);
    net_wr16be(out + 6, 0); net_wr16be(out + 8, 0); net_wr16be(out + 10, 0);
    while (name[i]) {
        if (name[i] == '.') {
            uint16_t label_len = (uint16_t)(n - label_start - 1u);
            if (label_len == 0 || label_len > NET_DNS_MAX_LABEL || count++ >= 127u)
                return 0;
            out[label_start] = (uint8_t)label_len;
            if (n + 1u >= cap) return 0;
            label_start = n++;
        } else {
            if ((uint8_t)name[i] < 0x21u || (uint8_t)name[i] > 0x7eu) return 0;
            if ((uint16_t)(n - label_start - 1u) >= NET_DNS_MAX_LABEL ||
                i >= NET_DNS_MAX_NAME || n >= cap) return 0;
            out[n++] = (uint8_t)name[i];
        }
        i++;
    }
    {
        uint16_t label_len = (uint16_t)(n - label_start - 1u);
        if (label_len == 0 || label_len > NET_DNS_MAX_LABEL || n + 5u >= cap)
            return 0;
        out[label_start] = (uint8_t)label_len;
    }
    out[n++] = 0;
    net_wr16be(out + n, 1); net_wr16be(out + n + 2, 1); return (uint16_t)(n + 4u);
}

static inline int net_dns_skip_name(const uint8_t *p, uint16_t len, uint16_t *off)
{
    uint16_t at = *off, jumps = 0;
    while (at < len) {
        uint8_t l = p[at++];
        if (l == 0) { *off = at; return 1; }
        if ((l & 0xc0u) == 0xc0u) {
            if (at >= len || ++jumps > 8u) return 0;
            *off = (uint16_t)(at + 1u); return 1;
        }
        if (l > NET_DNS_MAX_LABEL || (uint32_t)at + l > len) return 0;
        at = (uint16_t)(at + l);
    }
    return 0;
}

/* Validate response and return first A record matching query id. */
static inline int net_dns_parse_a(const uint8_t *p, uint16_t len, uint16_t id,
                                  uint32_t *address, uint32_t *ttl)
{
    uint16_t qd, an, off = 12; uint16_t i;
    if (!p || len < 12 || net_rd16be(p) != id || !(p[2] & 0x80u) ||
        (p[3] & 0x0fu) != 0) return 0;
    qd = net_rd16be(p + 4); an = net_rd16be(p + 6);
    if (qd == 0 || qd > 4 || an > 32) return 0;
    for (i = 0; i < qd; i++) {
        if (!net_dns_skip_name(p, len, &off) || (uint32_t)off + 4u > len) return 0;
        off = (uint16_t)(off + 4u);
    }
    for (i = 0; i < an; i++) {
        uint16_t type, cls, rdlen;
        if (!net_dns_skip_name(p, len, &off) || (uint32_t)off + 10u > len) return 0;
        type = net_rd16be(p + off); cls = net_rd16be(p + off + 2);
        if ((uint32_t)off + 10u > len) return 0;
        if (ttl) *ttl = net_rd32be(p + off + 4);
        rdlen = net_rd16be(p + off + 8);
        off += 10;
        if ((uint32_t)off + rdlen > len) return 0;
        if (type == 1 && cls == 1 && rdlen == 4) {
            if (address) *address = net_rd32be(p + off);
            return 1;
        }
        off = (uint16_t)(off + rdlen);
    }
    return 0;
}
#endif
