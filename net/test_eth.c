/* net/test_eth.c — 以太网/ARP/IPv4/ICMP/UDP 主机侧测试
 * 依据：规范第 10 节验收（ARP、ICMP、UDP、畸形输入、分片包）。
 */
#include "eth.h"
#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { printf("FAIL %d: %s\n", __LINE__, #x); return 1; } } while (0)

static const uint8_t MAC_A[6] = {0x52,0x54,0x00,0x12,0x34,0x56};
static const uint8_t MAC_B[6] = {0x52,0x54,0x00,0xAB,0xCD,0xEF};
static const uint8_t IP_A[4]  = {10,0,2,15};
static const uint8_t IP_B[4]  = {10,0,2,2};

/* 测试校验和：已知向量 */
static int test_csum(void)
{
    /* 全零的校验和 = 0xFFFF；单字节 0x00 也是 0xFFFF */
    uint16_t z = net_csum("\x00\x00\x00\x00", 4);
    CHECK(z == 0xFFFFu);
    /* 0x0000 取反 = 0xFFFF，正确 */
    /* 校验一个合法构造的 IPv4 头，其校验和应为 0 */
    uint8_t frame[100] = {0};
    net_ipv4_build(frame, IP_A, IP_B, NET_PROTO_ICMP, 8);
    const net_ipv4* ip = (const net_ipv4*)(frame + 14);
    CHECK(net_csum(ip, 20) == 0);
    printf("test_csum PASS\n");
    return 0;
}

/* 测试 ARP：请求构造与解析、应答构造与解析 */
static int test_arp(void)
{
    uint8_t frame[NET_MAX_FRAME] = {0};
    int n = net_arp_build_request(frame, sizeof(frame), MAC_A, IP_A, IP_B);
    CHECK(n >= (int)NET_MIN_FRAME);
    CHECK(net_eth_parse(frame, (uint16_t)n) == htons(NET_ETH_TYPE_ARP));

    uint8_t sha[6], spa[4], tha[6], tpa[4]; uint16_t op;
    CHECK(net_arp_parse(frame, (uint16_t)n, sha, spa, tha, tpa, &op) == 0);
    CHECK(op == NET_ARP_OP_REQ);
    CHECK(memcmp(sha, MAC_A, 6) == 0);
    CHECK(memcmp(spa, IP_A, 4) == 0);
    CHECK(memcmp(tpa, IP_B, 4) == 0);

    /* 构造应答 */
    uint8_t reply[NET_MAX_FRAME] = {0};
    n = net_arp_build_reply(reply, sizeof(reply), MAC_B, IP_B, sha, spa);
    CHECK(n >= (int)NET_MIN_FRAME);
    CHECK(net_arp_parse(reply, (uint16_t)n, sha, spa, tha, tpa, &op) == 0);
    CHECK(op == NET_ARP_OP_REPLY);
    CHECK(memcmp(sha, MAC_B, 6) == 0);
    CHECK(memcmp(spa, IP_B, 4) == 0);
    CHECK(memcmp(tha, MAC_A, 6) == 0);
    CHECK(memcmp(tpa, IP_A, 4) == 0);

    /* 畸形 ARP：截断的帧必须被拒绝 */
    CHECK(net_arp_parse(reply, 14 + 10, sha, spa, tha, tpa, &op) == -1);
    printf("test_arp PASS\n");
    return 0;
}

/* 测试 IPv4：合法包解析、校验和错误丢弃、分片包丢弃 */
static int test_ipv4(void)
{
    uint8_t frame[NET_MAX_FRAME] = {0};
    net_eth* e = (net_eth*)frame;
    memcpy(e->dst, MAC_A, 6); memcpy(e->src, MAC_B, 6);
    e->type = htons(NET_ETH_TYPE_IPV4);
    net_ipv4_build(frame, IP_B, IP_A, NET_PROTO_ICMP, 8);
    memset(frame + 34, 0xAA, 8); /* payload */

    uint8_t proto, src[4], dst[4]; uint16_t off, plen;
    CHECK(net_ipv4_parse(frame, 14 + 20 + 8, &proto, src, dst, &off, &plen) == 20);
    CHECK(proto == NET_PROTO_ICMP);
    CHECK(memcmp(src, IP_B, 4) == 0);
    CHECK(memcmp(dst, IP_A, 4) == 0);
    CHECK(off == 34);
    CHECK(plen == 8);

    /* 校验和错误：篡改源 IP 字节（不影响结构判断，只破坏校验和） */
    frame[26] ^= 0x01;
    CHECK(net_ipv4_parse(frame, 14 + 20 + 8, &proto, src, dst, &off, &plen) == -3);
    frame[26] ^= 0x01;

    /* 分片包（MF 置位）必须被丢弃，返回 -2 */
    net_ipv4* ip = (net_ipv4*)(frame + 14);
    ip->frag_off = htons(NET_IPV4_FRAG_MF);
    ip->hdr_csum = 0;
    ip->hdr_csum = htons(net_csum(ip, 20));
    CHECK(net_ipv4_parse(frame, 14 + 20 + 8, &proto, src, dst, &off, &plen) == -2);
    /* 分片偏移非 0 也必须丢弃 */
    ip->frag_off = htons(1);
    ip->hdr_csum = 0;
    ip->hdr_csum = htons(net_csum(ip, 20));
    CHECK(net_ipv4_parse(frame, 14 + 20 + 8, &proto, src, dst, &off, &plen) == -2);

    /* 截断的包被拒绝 */
    ip->frag_off = 0;
    ip->hdr_csum = 0;
    ip->hdr_csum = htons(net_csum(ip, 20));
    CHECK(net_ipv4_parse(frame, 14 + 10, &proto, src, dst, &off, &plen) < 0);

    printf("test_ipv4 PASS\n");
    return 0;
}

/* 测试 ICMP：echo 请求构造、应答构造、校验和 */
static int test_icmp(void)
{
    uint8_t frame[NET_MAX_FRAME] = {0};
    net_eth* e = (net_eth*)frame;
    memcpy(e->dst, MAC_A, 6); memcpy(e->src, MAC_B, 6);
    e->type = htons(NET_ETH_TYPE_IPV4);
    net_ipv4_build(frame, IP_B, IP_A, NET_PROTO_ICMP, 8 + 16);

    CHECK(net_icmp_build_echo_request(frame, sizeof(frame), 34, 16, 0xAB) == 0);
    net_icmp* ic = (net_icmp*)(frame + 34);
    CHECK(ic->type == NET_ICMP_ECHO_REQ);
    CHECK(net_csum(frame + 34, 24) == 0);
    CHECK(frame[42] == 0xAB);

    /* 原地改成应答 */
    CHECK(net_icmp_build_echo_reply(frame, sizeof(frame), 34, 24) == 0);
    ic = (net_icmp*)(frame + 34);
    CHECK(ic->type == NET_ICMP_ECHO_REPLY);
    CHECK(net_csum(frame + 34, 24) == 0);
    CHECK(frame[42] == 0xAB); /* payload 原样回显 */

    printf("test_icmp PASS\n");
    return 0;
}

/* 测试 UDP：构造、解析、校验和 */
static int test_udp(void)
{
    uint8_t frame[NET_MAX_FRAME] = {0};
    net_eth* e = (net_eth*)frame;
    memcpy(e->dst, MAC_A, 6); memcpy(e->src, MAC_B, 6);
    e->type = htons(NET_ETH_TYPE_IPV4);
    net_ipv4_build(frame, IP_A, IP_B, NET_PROTO_UDP, 8 + 5);

    const char payload[] = "hello";
    net_udp_build(frame, IP_A, IP_B, 1234, 53, payload, 5);

    uint16_t sport, dport, off, plen;
    CHECK(net_udp_parse(frame, 34, 8 + 5, &sport, &dport, &off, &plen) == 0);
    CHECK(sport == 1234);
    CHECK(dport == 53);
    CHECK(off == 42);
    CHECK(plen == 5);
    CHECK(memcmp(frame + off, payload, 5) == 0);
    /* 校验伪头校验和 */
    net_udp* u = (net_udp*)(frame + 34);
    CHECK(net_pseudo_csum(IP_A, IP_B, NET_PROTO_UDP, 13, u) == 0);

    /* 截断的 UDP 被拒绝 */
    CHECK(net_udp_parse(frame, 34, 4, &sport, &dport, &off, &plen) == -1);

    printf("test_udp PASS\n");
    return 0;
}

int main(void)
{
    if (test_csum()) return 1;
    if (test_arp()) return 1;
    if (test_ipv4()) return 1;
    if (test_icmp()) return 1;
    if (test_udp()) return 1;
    printf("ALL ETH TESTS PASS\n");
    return 0;
}
