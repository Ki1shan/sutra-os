/*
 * kernel/net/net.h — v0.5 G-F pure network-protocol logic (Ethernet + ARP).
 *
 * The hardware-INDEPENDENT half of the minimal network stack: build and parse
 * Ethernet frames and ARP request/reply packets. It touches no device, no port
 * I/O, no DMA — it works only on caller-provided byte buffers — so every byte of
 * it is host-tested in tests/kernel/test_net.c against fixed, hand-verified frame
 * fixtures (rule 3). The rtl8139 driver (kernel/drivers/rtl8139.c) is the
 * mechanism that puts these frames on the wire and pulls received frames off it;
 * net_selftest() in kernel_main.c wires the two together and is the QEMU gate.
 *
 * All multi-byte protocol fields are network byte order (big-endian). IPv4
 * addresses are carried in this code as host-order uint32 (net_ipv4(a,b,c,d))
 * and serialized big-endian on the wire by net_wr32be. Byte movement is done
 * with explicit byte loops (net_mac_copy) — never a struct assignment or an
 * array copy the compiler could lower to memcpy — preserving the kernel's
 * nm-clean discipline (no implicit memcpy/memset/memmove/memcmp), the same rule
 * fat_copy/ipc_copy/vfs_copy follow.
 *
 * IPv4 + ICMP live in the same file once G-F Part B lands; Part A is Ethernet +
 * ARP, which is what proves the NIC can transmit and receive at all.
 */

#ifndef BUDDY_NET_H
#define BUDDY_NET_H

#include <stdint.h>

/* ---- Ethernet ------------------------------------------------------------- */
#define ETH_ALEN       6u
#define ETH_HDR_LEN    14u
#define ETH_MIN_FRAME  60u          /* minimum payload on the wire, excl. 4-byte CRC */
#define ETHERTYPE_ARP  0x0806u
#define ETHERTYPE_IPV4 0x0800u

/* ---- ARP ------------------------------------------------------------------ */
#define ARP_HTYPE_ETH  1u
#define ARP_PTYPE_IPV4 0x0800u
#define ARP_HLEN       6u
#define ARP_PLEN       4u
#define ARP_OP_REQUEST 1u
#define ARP_OP_REPLY   2u
#define ARP_PKT_LEN    28u                        /* the ARP body (after Ethernet)  */
#define ARP_FRAME_LEN  (ETH_HDR_LEN + ARP_PKT_LEN)/* 42: Ethernet + ARP, unpadded   */

/*
 * QEMU user-mode networking (SLIRP) topology — the fixed virtual network the
 * `-netdev user` backend presents (documented QEMU behaviour): the guest is
 * 10.0.2.0/24, the gateway/host alias that answers ARP and ICMP echo is
 * 10.0.2.2, DNS is 10.0.2.3, and the first DHCP-assigned guest address is
 * 10.0.2.15. G-F assigns 10.0.2.15 statically (no DHCP — rule 5) and ARPs the
 * gateway; the gateway's MAC is NOT hardcoded, it is learned from the reply.
 */
#define NET_IP_GUEST   net_ipv4(10, 0, 2, 15)
#define NET_IP_GATEWAY net_ipv4(10, 0, 2, 2)

/* ---- pure byte helpers (big-endian wire order) ---------------------------- */
static inline void net_wr16be(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xFF);
}

static inline void net_wr32be(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)(v & 0xFF);
}

static inline uint16_t net_rd16be(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static inline uint32_t net_rd32be(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16)
         | ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

/* Pack four octets into a host-order IPv4 address (a is the most significant). */
static inline uint32_t net_ipv4(uint8_t a, uint8_t b, uint8_t c, uint8_t d)
{
    return ((uint32_t)a << 24) | ((uint32_t)b << 16) | ((uint32_t)c << 8) | (uint32_t)d;
}

/* MAC compare / copy as explicit byte loops (nm-clean — never lowered to a
 * memcmp/memcpy). */
static inline int net_mac_eq(const uint8_t *a, const uint8_t *b)
{
    for (unsigned i = 0; i < ETH_ALEN; i++) {
        if (a[i] != b[i]) {
            return 0;
        }
    }
    return 1;
}

static inline void net_mac_copy(uint8_t *dst, const uint8_t *src)
{
    for (unsigned i = 0; i < ETH_ALEN; i++) {
        dst[i] = src[i];
    }
}

/* ---- Ethernet header ------------------------------------------------------ */
static inline uint32_t net_build_eth_header(uint8_t *buf, const uint8_t dst[6],
                                            const uint8_t src[6], uint16_t ethertype)
{
    net_mac_copy(buf, dst);
    net_mac_copy(buf + 6, src);
    net_wr16be(buf + 12, ethertype);
    return ETH_HDR_LEN;
}

static inline uint16_t     net_eth_ethertype(const uint8_t *frame) { return net_rd16be(frame + 12); }
static inline const uint8_t *net_eth_dst(const uint8_t *frame)     { return frame; }
static inline const uint8_t *net_eth_src(const uint8_t *frame)     { return frame + 6; }

/* ---- ARP ------------------------------------------------------------------ */
/*
 * Build a complete broadcast ARP-request Ethernet frame into `buf`:
 * "who-has target_ip, tell src_ip/src_mac". Returns the UNPADDED frame length
 * (ARP_FRAME_LEN == 42); the transmit path pads to ETH_MIN_FRAME. `buf` must be
 * at least ETH_MIN_FRAME bytes.
 */
static inline uint32_t net_build_arp_request(uint8_t *buf, const uint8_t src_mac[6],
                                             uint32_t src_ip, uint32_t target_ip)
{
    /* Ethernet: destination = broadcast, source = us, type = ARP. */
    for (unsigned i = 0; i < ETH_ALEN; i++) {
        buf[i] = 0xFF;
    }
    net_mac_copy(buf + 6, src_mac);
    net_wr16be(buf + 12, (uint16_t)ETHERTYPE_ARP);

    /* ARP body. */
    uint8_t *a = buf + ETH_HDR_LEN;
    net_wr16be(a + 0, (uint16_t)ARP_HTYPE_ETH);
    net_wr16be(a + 2, (uint16_t)ARP_PTYPE_IPV4);
    a[4] = (uint8_t)ARP_HLEN;
    a[5] = (uint8_t)ARP_PLEN;
    net_wr16be(a + 6, (uint16_t)ARP_OP_REQUEST);
    net_mac_copy(a + 8, src_mac);          /* sender hardware address */
    net_wr32be(a + 14, src_ip);            /* sender protocol address */
    for (unsigned i = 0; i < ETH_ALEN; i++) {
        a[18 + i] = 0;                     /* target hardware address: unknown */
    }
    net_wr32be(a + 24, target_ip);         /* target protocol address */
    return ARP_FRAME_LEN;
}

/*
 * Parse a received frame as an ARP REPLY. Returns 1 iff it is a well-formed
 * Ethernet/IPv4 ARP reply whose sender-protocol-address equals `want_ip`, and
 * fills out_mac[6] with the sender hardware address (the address we were
 * resolving). Returns 0 for anything else (too short, not ARP, not a reply,
 * wrong sender IP) — no partial writes to out_mac on a 0 return.
 */
static inline int net_parse_arp_reply(const uint8_t *frame, uint32_t len,
                                      uint32_t want_ip, uint8_t out_mac[6])
{
    if (len < ARP_FRAME_LEN) {
        return 0;
    }
    if (net_eth_ethertype(frame) != ETHERTYPE_ARP) {
        return 0;
    }
    const uint8_t *a = frame + ETH_HDR_LEN;
    if (net_rd16be(a + 0) != ARP_HTYPE_ETH)  { return 0; }
    if (net_rd16be(a + 2) != ARP_PTYPE_IPV4) { return 0; }
    if (a[4] != ARP_HLEN || a[5] != ARP_PLEN){ return 0; }
    if (net_rd16be(a + 6) != ARP_OP_REPLY)   { return 0; }
    if (net_rd32be(a + 14) != want_ip)       { return 0; }  /* sender protocol addr */
    net_mac_copy(out_mac, a + 8);                            /* sender hardware addr */
    return 1;
}

#endif /* BUDDY_NET_H */
