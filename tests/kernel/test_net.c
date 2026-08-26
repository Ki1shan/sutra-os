/*
 * tests/kernel/test_net.c — host unit tests for the pure network logic in net.h.
 *
 * net.h builds and parses Ethernet/ARP frames on caller-provided buffers with no
 * hardware, so it is fully exercised here against hand-computed frame fixtures
 * (rule 3). The rtl8139 mechanism that puts these frames on the wire is proven in
 * QEMU by net_selftest() + tests/integration/net_test.py. Build/run:
 *   gcc -Wall -Wextra -Ikernel/include -o /tmp/test_net tests/kernel/test_net.c
 *   /tmp/test_net
 */

#include <stdio.h>
#include <stdint.h>
#include "../../kernel/net/net.h"

static int tests_run = 0;
static int tests_failed = 0;

#define CHECK(cond, msg) do { \
    tests_run++; \
    if (!(cond)) { tests_failed++; printf("FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); } \
    else { printf("PASS: %s\n", msg); } \
} while (0)

static int bytes_eq(const uint8_t *a, const uint8_t *b, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        if (a[i] != b[i]) {
            return 0;
        }
    }
    return 1;
}

static const uint8_t OUR_MAC[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 }; /* QEMU default */
static const uint8_t GW_MAC[6]  = { 0x52, 0x55, 0x0A, 0x00, 0x02, 0x02 }; /* arbitrary in-test */

static void test_helpers(void)
{
    printf("\n-- byte helpers + IPv4 packing --\n");

    uint8_t buf[4];
    net_wr16be(buf, 0x0806);
    CHECK(buf[0] == 0x08 && buf[1] == 0x06, "wr16be is big-endian");
    CHECK(net_rd16be(buf) == 0x0806, "rd16be round-trips wr16be");

    net_wr32be(buf, 0x0A00020F);
    CHECK(buf[0] == 0x0A && buf[1] == 0x00 && buf[2] == 0x02 && buf[3] == 0x0F,
          "wr32be is big-endian");
    CHECK(net_rd32be(buf) == 0x0A00020Fu, "rd32be round-trips wr32be");

    CHECK(net_ipv4(10, 0, 2, 15) == 0x0A00020Fu, "net_ipv4 packs octets MSB-first");
    CHECK(NET_IP_GATEWAY == 0x0A000202u, "NET_IP_GATEWAY == 10.0.2.2");
    CHECK(NET_IP_GUEST == 0x0A00020Fu, "NET_IP_GUEST == 10.0.2.15");

    uint8_t mac_copy[6];
    net_mac_copy(mac_copy, OUR_MAC);
    CHECK(net_mac_eq(mac_copy, OUR_MAC), "net_mac_copy + net_mac_eq round-trip");
    CHECK(!net_mac_eq(OUR_MAC, GW_MAC), "net_mac_eq distinguishes different MACs");
}

static void test_build_arp_request(void)
{
    printf("\n-- net_build_arp_request: exact 42-byte frame --\n");

    /* The exact bytes an ARP request for 10.0.2.2 from 10.0.2.15/OUR_MAC must
     * produce — hand-computed, not read back from the function under test. */
    const uint8_t expect[ARP_FRAME_LEN] = {
        /* Ethernet */
        0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,             /* dst = broadcast     */
        0x52,0x54,0x00,0x12,0x34,0x56,             /* src = OUR_MAC       */
        0x08,0x06,                                 /* ethertype = ARP     */
        /* ARP */
        0x00,0x01,                                 /* htype = Ethernet    */
        0x08,0x00,                                 /* ptype = IPv4        */
        0x06, 0x04,                                /* hlen=6, plen=4      */
        0x00,0x01,                                 /* opcode = request    */
        0x52,0x54,0x00,0x12,0x34,0x56,             /* sender HW = OUR_MAC */
        0x0A,0x00,0x02,0x0F,                       /* sender IP = 10.0.2.15 */
        0x00,0x00,0x00,0x00,0x00,0x00,             /* target HW = unknown */
        0x0A,0x00,0x02,0x02,                       /* target IP = 10.0.2.2 */
    };

    uint8_t frame[ETH_MIN_FRAME];
    uint32_t len = net_build_arp_request(frame, OUR_MAC, NET_IP_GUEST, NET_IP_GATEWAY);
    CHECK(len == ARP_FRAME_LEN, "ARP request is 42 bytes (unpadded)");
    CHECK(bytes_eq(frame, expect, ARP_FRAME_LEN), "ARP request bytes match the hand-computed frame");
    CHECK(net_eth_ethertype(frame) == ETHERTYPE_ARP, "ethertype reads back as ARP");
    CHECK(net_mac_eq(net_eth_src(frame), OUR_MAC), "eth src reads back as OUR_MAC");
}

/* Assemble an ARP reply frame into out[ARP_FRAME_LEN]. */
static void make_arp_reply(uint8_t *out, const uint8_t sender_mac[6], uint32_t sender_ip)
{
    net_build_eth_header(out, OUR_MAC, sender_mac, (uint16_t)ETHERTYPE_ARP);
    uint8_t *a = out + ETH_HDR_LEN;
    net_wr16be(a + 0, (uint16_t)ARP_HTYPE_ETH);
    net_wr16be(a + 2, (uint16_t)ARP_PTYPE_IPV4);
    a[4] = (uint8_t)ARP_HLEN;
    a[5] = (uint8_t)ARP_PLEN;
    net_wr16be(a + 6, (uint16_t)ARP_OP_REPLY);
    net_mac_copy(a + 8, sender_mac);
    net_wr32be(a + 14, sender_ip);
    net_mac_copy(a + 18, OUR_MAC);
    net_wr32be(a + 24, NET_IP_GUEST);
}

static void test_parse_arp_reply(void)
{
    printf("\n-- net_parse_arp_reply: positive + negative cases --\n");

    uint8_t reply[ARP_FRAME_LEN];
    make_arp_reply(reply, GW_MAC, NET_IP_GATEWAY);

    uint8_t got[6] = {0};
    CHECK(net_parse_arp_reply(reply, ARP_FRAME_LEN, NET_IP_GATEWAY, got) == 1,
          "valid ARP reply for the gateway parses");
    CHECK(net_mac_eq(got, GW_MAC), "parsed sender MAC == the gateway's MAC");

    /* Wrong sender IP: not a reply for who we asked about. */
    uint8_t got2[6] = {0};
    CHECK(net_parse_arp_reply(reply, ARP_FRAME_LEN, net_ipv4(10,0,2,3), got2) == 0,
          "ARP reply from a different IP is rejected");

    /* An ARP request (opcode 1), not a reply. */
    uint8_t request[ETH_MIN_FRAME];
    net_build_arp_request(request, GW_MAC, NET_IP_GATEWAY, NET_IP_GUEST);
    CHECK(net_parse_arp_reply(request, ARP_FRAME_LEN, NET_IP_GATEWAY, got2) == 0,
          "an ARP request (opcode 1) is not accepted as a reply");

    /* Too short. */
    CHECK(net_parse_arp_reply(reply, ARP_FRAME_LEN - 1, NET_IP_GATEWAY, got2) == 0,
          "a truncated frame is rejected");

    /* Wrong ethertype (flip to IPv4). */
    uint8_t bad_type[ARP_FRAME_LEN];
    for (uint32_t i = 0; i < ARP_FRAME_LEN; i++) { bad_type[i] = reply[i]; }
    net_wr16be(bad_type + 12, (uint16_t)ETHERTYPE_IPV4);
    CHECK(net_parse_arp_reply(bad_type, ARP_FRAME_LEN, NET_IP_GATEWAY, got2) == 0,
          "a non-ARP ethertype is rejected");
}

static void test_checksum(void)
{
    printf("\n-- internet checksum (RFC 1071), known-answer vector --\n");

    /* The canonical worked IPv4 header example: the header checksum field
     * (bytes 10..11) is 0xB861 for this exact 20-byte header. Hand-verified,
     * independent of the code under test. */
    uint8_t hdr[IPV4_HDR_LEN] = {
        0x45, 0x00, 0x00, 0x73, 0x00, 0x00, 0x40, 0x00, 0x40, 0x11,
        0xB8, 0x61, 0xC0, 0xA8, 0x00, 0x01, 0xC0, 0xA8, 0x00, 0xC7,
    };
    /* With the correct checksum in place, re-summing the whole header yields 0. */
    CHECK(net_checksum(hdr, IPV4_HDR_LEN) == 0x0000u,
          "a header with a valid checksum sums to zero");

    /* Zero the checksum field and the computation must reproduce 0xB861. */
    uint8_t z[IPV4_HDR_LEN];
    for (unsigned i = 0; i < IPV4_HDR_LEN; i++) { z[i] = hdr[i]; }
    z[10] = 0x00; z[11] = 0x00;
    CHECK(net_checksum(z, IPV4_HDR_LEN) == 0xB861u,
          "checksum over the header (field zeroed) == 0xB861");

    /* Odd length: a single 0xFF byte -> word 0xFF00 -> ~0xFF00 = 0x00FF. */
    uint8_t one[1] = { 0xFF };
    CHECK(net_checksum(one, 1) == 0x00FFu, "odd-length trailing byte handled");

    /* Flipping any bit must break validation (no longer sums to zero). */
    uint8_t bad[IPV4_HDR_LEN];
    for (unsigned i = 0; i < IPV4_HDR_LEN; i++) { bad[i] = hdr[i]; }
    bad[4] ^= 0x01;
    CHECK(net_checksum(bad, IPV4_HDR_LEN) != 0x0000u,
          "a corrupted header no longer sums to zero");
}

static void test_ipv4(void)
{
    printf("\n-- net_build_ipv4_header + net_parse_ipv4 --\n");

    /* Build a header in the REPLY direction (from the gateway to us) — exactly
     * what net_selftest() parses off the wire — so the accept case is realistic. */
    uint8_t p[IPV4_HDR_LEN + 4];
    p[IPV4_HDR_LEN + 0] = 0xDE; p[IPV4_HDR_LEN + 1] = 0xAD;
    p[IPV4_HDR_LEN + 2] = 0xBE; p[IPV4_HDR_LEN + 3] = 0xEF;   /* 4-byte payload */
    net_build_ipv4_header(p, NET_IP_GATEWAY, NET_IP_GUEST, (uint8_t)IPV4_PROTO_ICMP, 4, 0x1234);

    CHECK(p[0] == 0x45, "version/IHL byte is 0x45");
    CHECK(p[9] == IPV4_PROTO_ICMP, "protocol byte is ICMP");
    CHECK(net_rd16be(p + 2) == IPV4_HDR_LEN + 4, "total length = header + payload");
    CHECK(net_rd32be(p + 12) == NET_IP_GATEWAY, "source address written");
    CHECK(net_rd32be(p + 16) == NET_IP_GUEST, "destination address written");
    CHECK(net_checksum(p, IPV4_HDR_LEN) == 0, "built header carries a valid checksum");

    uint32_t off = 0, plen = 0;
    CHECK(net_parse_ipv4(p, sizeof(p), (uint8_t)IPV4_PROTO_ICMP,
                         NET_IP_GATEWAY, NET_IP_GUEST, &off, &plen) == 1,
          "parse accepts the header for a reply (src=gw, dst=us)");
    CHECK(off == IPV4_HDR_LEN && plen == 4, "payload offset/length reported correctly");

    /* Negatives. */
    CHECK(net_parse_ipv4(p, sizeof(p), (uint8_t)IPV4_PROTO_ICMP,
                         NET_IP_GUEST, NET_IP_GATEWAY, &off, &plen) == 0,
          "swapped src/dst rejected");
    CHECK(net_parse_ipv4(p, sizeof(p), 6 /* TCP */,
                         NET_IP_GATEWAY, NET_IP_GUEST, &off, &plen) == 0,
          "wrong protocol rejected");
    uint8_t corrupt[IPV4_HDR_LEN + 4];
    for (unsigned i = 0; i < sizeof(corrupt); i++) { corrupt[i] = p[i]; }
    corrupt[8] ^= 0xFF;   /* mangle TTL -> checksum no longer valid */
    CHECK(net_parse_ipv4(corrupt, sizeof(corrupt), (uint8_t)IPV4_PROTO_ICMP,
                         NET_IP_GATEWAY, NET_IP_GUEST, &off, &plen) == 0,
          "bad header checksum rejected");
}

static void test_icmp_echo(void)
{
    printf("\n-- net_build_icmp_echo + net_parse_icmp_echo_reply --\n");

    /* Build an echo REQUEST with an 8-byte payload, then flip type->reply so the
     * reply parser (which expects type 0) accepts it — modelling the round trip. */
    uint8_t msg[ICMP_HDR_LEN + 8];
    const uint8_t payload[8] = { 'B','U','D','D','Y','O','S','!' };
    for (unsigned i = 0; i < 8; i++) { msg[ICMP_HDR_LEN + i] = payload[i]; }
    net_build_icmp_echo(msg, (uint8_t)ICMP_TYPE_ECHO_REQUEST, 0xB0DD, 1, 8);

    CHECK(msg[0] == ICMP_TYPE_ECHO_REQUEST, "type is echo request");
    CHECK(net_rd16be(msg + 4) == 0xB0DDu, "identifier written");
    CHECK(net_rd16be(msg + 6) == 1u, "sequence written");
    CHECK(net_checksum(msg, sizeof(msg)) == 0, "built message carries a valid checksum");

    /* Turn it into the matching reply: type 0, recompute the checksum. */
    uint8_t rep[ICMP_HDR_LEN + 8];
    for (unsigned i = 0; i < sizeof(rep); i++) { rep[i] = msg[i]; }
    net_build_icmp_echo(rep, (uint8_t)ICMP_TYPE_ECHO_REPLY, 0xB0DD, 1, 8);

    CHECK(net_parse_icmp_echo_reply(rep, sizeof(rep), 0xB0DD, 1) == 1,
          "matching echo reply parses");
    CHECK(net_parse_icmp_echo_reply(rep, sizeof(rep), 0xB0DD, 2) == 0,
          "wrong sequence rejected");
    CHECK(net_parse_icmp_echo_reply(rep, sizeof(rep), 0x0000, 1) == 0,
          "wrong identifier rejected");
    CHECK(net_parse_icmp_echo_reply(msg, sizeof(msg), 0xB0DD, 1) == 0,
          "an echo request (type 8) is not accepted as a reply");
    rep[9] ^= 0xFF;   /* corrupt a payload byte -> checksum breaks */
    CHECK(net_parse_icmp_echo_reply(rep, sizeof(rep), 0xB0DD, 1) == 0,
          "corrupted payload (bad checksum) rejected");
}

int main(void)
{
    test_helpers();
    test_build_arp_request();
    test_parse_arp_reply();
    test_checksum();
    test_ipv4();
    test_icmp_echo();

    printf("\n=== %d/%d tests passed ===\n", tests_run - tests_failed, tests_run);
    return tests_failed == 0 ? 0 : 1;
}
