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
 * IPv4 + ICMP live in the same file (G-F Part B); Part A was Ethernet + ARP,
 * which proves the NIC can transmit and receive at all. Part B adds the IPv4
 * header, the ICMP echo request/reply, and the RFC 1071 internet checksum they
 * share — all still pure, host-tested logic on caller-provided buffers.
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
#define NET_ARP_CACHE_SIZE 16u
#define NET_ARP_CACHE_TTL 300u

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

/* Runtime IPv4 state. Addresses are host-order values as used by net_ipv4(). */
struct net_ipv4_config {
    uint32_t address;
    uint32_t netmask;
    uint32_t gateway;
    uint32_t dns;
    uint32_t server_id;
    uint32_t lease_seconds;
    uint8_t valid;
    uint8_t dhcp;
};

struct net_arp_entry {
    uint32_t ip;
    uint32_t expires;
    uint8_t mac[ETH_ALEN];
    uint8_t valid;
};

struct net_arp_cache {
    struct net_arp_entry entries[NET_ARP_CACHE_SIZE];
};
static inline uint32_t net_ipv4(uint8_t, uint8_t, uint8_t, uint8_t);
static inline void net_mac_copy(uint8_t *dst, const uint8_t *src);

static inline void net_ipv4_config_static(struct net_ipv4_config *c)
{
    c->address = NET_IP_GUEST;
    c->netmask = net_ipv4(255, 255, 255, 0);
    c->gateway = NET_IP_GATEWAY;
    c->dns = net_ipv4(10, 0, 2, 3);
    c->server_id = 0;
    c->lease_seconds = 0;
    c->valid = 1;
    c->dhcp = 0;
}

static inline void net_arp_cache_init(struct net_arp_cache *c)
{
    for (unsigned i = 0; i < NET_ARP_CACHE_SIZE; i++) c->entries[i].valid = 0;
}

static inline void net_arp_cache_expire(struct net_arp_cache *c, uint32_t now)
{
    for (unsigned i = 0; i < NET_ARP_CACHE_SIZE; i++)
        if (c->entries[i].valid && c->entries[i].expires <= now) c->entries[i].valid = 0;
}

static inline int net_arp_cache_lookup(struct net_arp_cache *c, uint32_t ip,
                                       uint32_t now, uint8_t mac[6])
{
    net_arp_cache_expire(c, now);
    for (unsigned i = 0; i < NET_ARP_CACHE_SIZE; i++)
        if (c->entries[i].valid && c->entries[i].ip == ip) {
            net_mac_copy(mac, c->entries[i].mac);
            return 1;
        }
    return 0;
}

static inline void net_arp_cache_put(struct net_arp_cache *c, uint32_t ip,
                                     const uint8_t mac[6], uint32_t now, uint32_t ttl)
{
    unsigned slot = NET_ARP_CACHE_SIZE;
    for (unsigned i = 0; i < NET_ARP_CACHE_SIZE; i++)
        if (c->entries[i].valid && c->entries[i].ip == ip) { slot = i; break; }
    if (slot == NET_ARP_CACHE_SIZE)
        for (unsigned i = 0; i < NET_ARP_CACHE_SIZE; i++)
            if (!c->entries[i].valid) { slot = i; break; }
    if (slot == NET_ARP_CACHE_SIZE) slot = (unsigned)(ip % NET_ARP_CACHE_SIZE);
    c->entries[slot].ip = ip;
    c->entries[slot].expires = now + (ttl ? ttl : NET_ARP_CACHE_TTL);
    net_mac_copy(c->entries[slot].mac, mac);
    c->entries[slot].valid = 1;
}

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

/* ---- internet checksum (RFC 1071) ----------------------------------------- */
/*
 * The 16-bit one's-complement of the one's-complement sum of `len` bytes, taken
 * as big-endian 16-bit words (an odd trailing byte is the high byte of a final
 * word whose low byte is zero). Endianness-consistent: computed over big-endian
 * words and stored big-endian, it validates to 0 when re-summed over a frame
 * whose checksum field is already in place — so net_checksum(hdr, len) == 0 is
 * the "checksum valid" test, and net_checksum(hdr_with_field_zeroed, len) is the
 * value to store. ICMP checksums the whole message; IPv4 checksums only its
 * 20-byte header (no pseudo-header — that is a TCP/UDP concern, out of scope).
 */
static inline uint16_t net_checksum(const uint8_t *data, uint32_t len)
{
    uint32_t sum = 0;
    uint32_t i = 0;
    for (; i + 1u < len; i += 2u) {
        sum += ((uint32_t)data[i] << 8) | (uint32_t)data[i + 1];
    }
    if (i < len) {                       /* odd trailing byte */
        sum += (uint32_t)data[i] << 8;
    }
    while (sum >> 16) {
        sum = (sum & 0xFFFFu) + (sum >> 16);
    }
    return (uint16_t)(~sum & 0xFFFFu);
}

/* ---- IPv4 ----------------------------------------------------------------- */
#define IPV4_HDR_LEN     20u
#define IPV4_VERSION_IHL 0x45u   /* version 4, IHL 5 => 20-byte header, no options */
#define IPV4_PROTO_ICMP  1u
#define IPV4_DEFAULT_TTL 64u

/*
 * Build a 20-byte IPv4 header (no options) at `p` for a `payload_len`-byte
 * payload of protocol `proto`, and fill in its header checksum. The caller
 * places the payload at p + IPV4_HDR_LEN (before or after — the IPv4 checksum
 * covers only the header). `ident` is the IP identification field.
 */
static inline void net_build_ipv4_header(uint8_t *p, uint32_t src_ip, uint32_t dst_ip,
                                         uint8_t proto, uint16_t payload_len, uint16_t ident)
{
    p[0] = IPV4_VERSION_IHL;
    p[1] = 0x00;                                     /* DSCP/ECN */
    net_wr16be(p + 2, (uint16_t)(IPV4_HDR_LEN + payload_len)); /* total length */
    net_wr16be(p + 4, ident);
    net_wr16be(p + 6, 0x0000);                       /* flags + fragment offset */
    p[8] = (uint8_t)IPV4_DEFAULT_TTL;
    p[9] = proto;
    net_wr16be(p + 10, 0x0000);                      /* checksum field: zero to compute */
    net_wr32be(p + 12, src_ip);
    net_wr32be(p + 16, dst_ip);
    net_wr16be(p + 10, net_checksum(p, IPV4_HDR_LEN));
}

/*
 * Validate a received IPv4 header at `p` (of at least `len` bytes available):
 * version 4 / IHL 5, protocol == want_proto, a correct header checksum, and
 * source/destination addresses == want_src/want_dst. On success returns 1 and
 * sets *payload_off (== IPV4_HDR_LEN) and *payload_len (from the total-length
 * field, bounded by `len`). Returns 0 otherwise — no partial output writes.
 */
static inline int net_parse_ipv4(const uint8_t *p, uint32_t len, uint8_t want_proto,
                                 uint32_t want_src, uint32_t want_dst,
                                 uint32_t *payload_off, uint32_t *payload_len)
{
    if (len < IPV4_HDR_LEN)                { return 0; }
    if (p[0] != IPV4_VERSION_IHL)          { return 0; }  /* v4, IHL5, no options */
    if (p[9] != want_proto)                { return 0; }
    if (net_checksum(p, IPV4_HDR_LEN) != 0){ return 0; }  /* header checksum invalid */
    if (net_rd32be(p + 12) != want_src)    { return 0; }
    if (net_rd32be(p + 16) != want_dst)    { return 0; }
    uint16_t total = net_rd16be(p + 2);
    if (total < IPV4_HDR_LEN || (uint32_t)total > len) {
        return 0;
    }
    *payload_off = IPV4_HDR_LEN;
    *payload_len = (uint32_t)total - IPV4_HDR_LEN;
    return 1;
}

#define IPV4_PROTO_UDP 17u
#define UDP_HDR_LEN 8u

static inline void net_build_udp_header(uint8_t *p, uint16_t src_port,
                                        uint16_t dst_port, uint16_t payload_len)
{
    net_wr16be(p, src_port);
    net_wr16be(p + 2, dst_port);
    net_wr16be(p + 4, (uint16_t)(UDP_HDR_LEN + payload_len));
    net_wr16be(p + 6, 0); /* IPv4 UDP checksum may be zero (RFC 768). */
}

static inline uint16_t net_udp_checksum(uint32_t src_ip, uint32_t dst_ip,
                                        const uint8_t *udp, uint16_t len)
{
    uint32_t sum = (src_ip >> 16) + (src_ip & 0xFFFFu) +
                   (dst_ip >> 16) + (dst_ip & 0xFFFFu) +
                   (uint32_t)IPV4_PROTO_UDP + len;
    for (uint32_t i = 0; i + 1u < len; i += 2u) {
        uint16_t word = (i == 6u) ? 0 : net_rd16be(udp + i);
        sum += word;
    }
    if (len & 1u) sum += (uint32_t)udp[len - 1u] << 8;
    while (sum >> 16) sum = (sum & 0xFFFFu) + (sum >> 16);
    return (uint16_t)(~sum & 0xFFFFu);
}

static inline int net_parse_udp(const uint8_t *p, uint32_t len, uint16_t want_src,
                                uint16_t want_dst, uint32_t *payload_off,
                                uint32_t *payload_len)
{
    if (len < UDP_HDR_LEN || net_rd16be(p) != want_src ||
        net_rd16be(p + 2) != want_dst) return 0;
    uint16_t total = net_rd16be(p + 4);
    if (total < UDP_HDR_LEN || total > len) return 0;
    *payload_off = UDP_HDR_LEN;
    *payload_len = (uint32_t)total - UDP_HDR_LEN;
    return 1;
}

static inline int net_parse_ipv4_any(const uint8_t *p, uint32_t len, uint8_t want_proto,
                                     uint32_t *src_ip, uint32_t *dst_ip,
                                     uint32_t *payload_off, uint32_t *payload_len)
{
    if (len < IPV4_HDR_LEN || p[0] != IPV4_VERSION_IHL || p[9] != want_proto ||
        net_checksum(p, IPV4_HDR_LEN) != 0) return 0;
    uint16_t total = net_rd16be(p + 2);
    if (total < IPV4_HDR_LEN || total > len) return 0;
    *src_ip = net_rd32be(p + 12);
    *dst_ip = net_rd32be(p + 16);
    *payload_off = IPV4_HDR_LEN;
    *payload_len = (uint32_t)total - IPV4_HDR_LEN;
    return 1;
}

/* ---- ICMP (echo) ---------------------------------------------------------- */
#define ICMP_HDR_LEN           8u
#define ICMP_TYPE_ECHO_REPLY   0u
#define ICMP_TYPE_ECHO_REQUEST 8u
#define ICMP_CODE_ECHO         0u

/*
 * Fill in an ICMP echo header (type/code/id/seq) at `p` and its checksum. The
 * `data_len` payload bytes must ALREADY be in place at p + ICMP_HDR_LEN, because
 * the ICMP checksum covers the whole message (header + data). Use
 * ICMP_TYPE_ECHO_REQUEST to ping.
 */
static inline void net_build_icmp_echo(uint8_t *p, uint8_t type, uint16_t ident,
                                       uint16_t seq, uint16_t data_len)
{
    p[0] = type;
    p[1] = (uint8_t)ICMP_CODE_ECHO;
    net_wr16be(p + 2, 0x0000);                       /* checksum field: zero to compute */
    net_wr16be(p + 4, ident);
    net_wr16be(p + 6, seq);
    net_wr16be(p + 2, net_checksum(p, (uint32_t)ICMP_HDR_LEN + data_len));
}

/* DHCP wire helpers (BOOTP message plus options). These are deliberately
 * stateless so a driver or a future UDP layer can own retransmission policy. */
#define DHCP_MAGIC 0x63825363u
#define DHCP_DISCOVER 1u
#define DHCP_OFFER 2u
#define DHCP_REQUEST 3u
#define DHCP_ACK 5u
#define DHCP_CLIENT_PORT 68u
#define DHCP_SERVER_PORT 67u
#define DHCP_FIXED_LEN 236u
#define DHCP_COOKIE_LEN 4u

static inline uint32_t net_build_dhcp_discover(uint8_t *p, const uint8_t mac[6],
                                               uint32_t xid)
{
    for (unsigned i = 0; i < DHCP_FIXED_LEN + 64u; i++) p[i] = 0;
    p[0] = 1; p[1] = 1; p[2] = 6;
    p[10] = 0x80; /* request broadcast replies while ciaddr is zero */
    net_wr32be(p + 4, xid);
    net_mac_copy(p + 28, mac);
    net_wr32be(p + DHCP_FIXED_LEN, DHCP_MAGIC);
    uint32_t n = DHCP_FIXED_LEN + 4;
    p[n++] = 53; p[n++] = 1; p[n++] = DHCP_DISCOVER;
    p[n++] = 55; p[n++] = 3; p[n++] = 1; p[n++] = 3; p[n++] = 6;
    p[n++] = 255;
    return n;
}

static inline uint32_t net_build_dhcp_request(uint8_t *p, const uint8_t mac[6],
                                              uint32_t xid, uint32_t requested_ip,
                                              uint32_t server_id)
{
    (void)net_build_dhcp_discover(p, mac, xid);
    uint32_t n = DHCP_FIXED_LEN + 4;
    p[n++] = 53; p[n++] = 1; p[n++] = DHCP_REQUEST;
    p[n++] = 50; p[n++] = 4; net_wr32be(p + n, requested_ip); n += 4;
    p[n++] = 54; p[n++] = 4; net_wr32be(p + n, server_id); n += 4;
    p[n++] = 55; p[n++] = 3; p[n++] = 1; p[n++] = 3; p[n++] = 6;
    p[n++] = 255;
    return n;
}

static inline int net_parse_dhcp(const uint8_t *p, uint32_t len, uint32_t xid,
                                 uint8_t want_type, struct net_ipv4_config *out)
{
    if (len < DHCP_FIXED_LEN + 4 || p[0] != 2 || net_rd32be(p + 4) != xid ||
        net_rd32be(p + DHCP_FIXED_LEN) != DHCP_MAGIC) return 0;
    uint8_t type = 0; uint32_t mask = 0, gw = 0, dns = 0, lease = 0, server = 0;
    uint32_t i = DHCP_FIXED_LEN + 4;
    while (i < len) {
        uint8_t tag = p[i++];
        if (tag == 255) break;
        if (tag == 0) continue;
        if (i >= len || i + p[i] >= len) return 0;
        uint8_t olen = p[i++];
        if (tag == 53 && olen == 1) type = p[i];
        else if (tag == 1 && olen == 4) mask = net_rd32be(p + i);
        else if (tag == 3 && olen >= 4) gw = net_rd32be(p + i);
        else if (tag == 6 && olen >= 4) dns = net_rd32be(p + i);
        else if (tag == 51 && olen == 4) lease = net_rd32be(p + i);
        else if (tag == 54 && olen == 4) server = net_rd32be(p + i);
        i += olen;
    }
    if (type != want_type || p[16] == 0) return 0;
    out->address = net_rd32be(p + 16); out->netmask = mask;
    out->gateway = gw; out->dns = dns; out->lease_seconds = lease;
    out->server_id = server;
    out->valid = 1; out->dhcp = 1;
    return 1;
}

/*
 * Validate an ICMP echo REPLY of total length `len` (header + data) at `p`: type
 * 0 / code 0, a correct checksum over the whole message, and matching identifier
 * and sequence. Returns 1, else 0.
 */
static inline int net_parse_icmp_echo_reply(const uint8_t *p, uint32_t len,
                                            uint16_t want_ident, uint16_t want_seq)
{
    if (len < ICMP_HDR_LEN)                  { return 0; }
    if (p[0] != ICMP_TYPE_ECHO_REPLY)        { return 0; }
    if (p[1] != ICMP_CODE_ECHO)              { return 0; }
    if (net_checksum(p, len) != 0)           { return 0; }  /* checksum invalid */
    if (net_rd16be(p + 4) != want_ident)     { return 0; }
    if (net_rd16be(p + 6) != want_seq)       { return 0; }
    return 1;
}

#endif /* BUDDY_NET_H */
