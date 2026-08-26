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

int main(void)
{
    test_helpers();
    test_build_arp_request();
    test_parse_arp_reply();

    printf("\n=== %d/%d tests passed ===\n", tests_run - tests_failed, tests_run);
    return tests_failed == 0 ? 0 : 1;
}
