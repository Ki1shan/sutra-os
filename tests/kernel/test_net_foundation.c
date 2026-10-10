#include <stdio.h>
#include <stdint.h>
#include "../../kernel/net/net.h"

int main(void)
{
    uint8_t mac[6] = {0,1,2,3,4,5}, out[6], packet[300];
    struct net_arp_cache cache;
    struct net_ipv4_config cfg;
    net_arp_cache_init(&cache);
    net_arp_cache_put(&cache, net_ipv4(1,2,3,4), mac, 10, 5);
    if (!net_arp_cache_lookup(&cache, net_ipv4(1,2,3,4), 14, out) ||
        !net_mac_eq(mac, out) ||
        net_arp_cache_lookup(&cache, net_ipv4(1,2,3,4), 15, out)) return 1;
    uint32_t xid = 0x12345678u;
    uint32_t len = net_build_dhcp_discover(packet, mac, xid);
    if (len != 249 || packet[240] != 53 || packet[242] != DHCP_DISCOVER) return 2;
    /* A minimal OFFER fixture: yiaddr plus message type and subnet options. */
    packet[0] = 2; net_wr32be(packet + 4, xid); net_wr32be(packet + 16, net_ipv4(10,0,2,15));
    net_wr32be(packet + 236, DHCP_MAGIC);
    packet[240]=53; packet[241]=1; packet[242]=DHCP_OFFER;
    packet[243]=1; packet[244]=4; net_wr32be(packet+245, net_ipv4(255,255,255,0));
    packet[249]=255;
    if (!net_parse_dhcp(packet, 250, xid, DHCP_OFFER, &cfg) ||
        cfg.address != net_ipv4(10,0,2,15) || cfg.netmask != net_ipv4(255,255,255,0)) return 3;
    uint8_t udp[32];
    uint32_t payload_off = 0, payload_len = 0;
    net_build_udp_header(udp, 68, 67, 4);
    udp[8] = 1; udp[9] = 2; udp[10] = 3; udp[11] = 4;
    if (!net_parse_udp(udp, 12, 68, 67, &payload_off, &payload_len) ||
        payload_off != 8 || payload_len != 4) return 4;
    net_wr16be(udp + 4, 7);
    if (net_parse_udp(udp, 12, 68, 67, &payload_off, &payload_len)) return 5;
    uint16_t checksum = net_udp_checksum(net_ipv4(1,2,3,4), net_ipv4(5,6,7,8), udp, 12);
    net_wr16be(udp + 6, checksum);
    net_wr16be(udp + 6, 0);
    if (net_udp_checksum(net_ipv4(1,2,3,4), net_ipv4(5,6,7,8), udp, 12) != checksum) return 6;
    puts("network foundation tests passed");
    return 0;
}
