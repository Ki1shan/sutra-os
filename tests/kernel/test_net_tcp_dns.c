#include <stdio.h>
#include <string.h>
#include "../../kernel/net/tcp.h"
#include "../../kernel/net/dns.h"

int main(void)
{
    struct net_tcp_socket s; struct net_tcp_segment syn, in, out;
    uint8_t dns[512]; uint32_t ip, ttl; uint16_t qlen;
    net_tcp_init(&s);
    if (net_tcp_connect(&s, net_ipv4(10,0,0,1), 40000, net_ipv4(10,0,0,2),
                        80, 100, 0) || !net_tcp_syn(&s, &syn) ||
        s.state != NET_TCP_SYN_SENT) return 1;
    memset(in.bytes, 0, sizeof(in.bytes));
    net_wr16be(in.bytes, 80); net_wr16be(in.bytes + 2, 40000);
    net_wr32be(in.bytes + 4, 900); net_wr32be(in.bytes + 8, 101);
    in.bytes[12] = 0x50; in.bytes[13] = NET_TCP_SYN | NET_TCP_ACK;
    net_wr16be(in.bytes + 14, 4096);
    net_wr16be(in.bytes + 16, 0);
    net_wr16be(in.bytes + 16, net_tcp_checksum(s.remote_ip, s.local_ip,
                                                in.bytes, 20));
    if (net_tcp_input(&s, in.bytes, 20, 1, &out) != 1 ||
        s.state != NET_TCP_ESTABLISHED) return 2;
    qlen = net_dns_query(dns, sizeof(dns), "example.com", 0x1234);
    if (!qlen || net_rd16be(dns) != 0x1234 || dns[12] != 7) return 3;
    dns[qlen] = 0xc0; dns[qlen + 1] = 0x0c; net_wr16be(dns + qlen + 2, 1);
    net_wr16be(dns + qlen + 4, 1); net_wr32be(dns + qlen + 6, 60);
    net_wr16be(dns + qlen + 10, 4); net_wr32be(dns + qlen + 12, net_ipv4(1,2,3,4));
    net_wr16be(dns + 6, 1); dns[2] |= 0x80; qlen += 16;
    if (!net_dns_parse_a(dns, qlen, 0x1234, &ip, &ttl) ||
        ip != net_ipv4(1,2,3,4) || ttl != 60) return 4;
    puts("tcp/dns tests passed"); return 0;
}
