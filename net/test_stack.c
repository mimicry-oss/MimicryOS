/* net/test_stack.c — 统一协议栈主机测试（规范 5.1 / 10 节）
 * 环回模拟：平台收帧队列里可注入对端应答，send_frame 捕获发出的帧。
 */
#include "stack.h"
#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { printf("FAIL %d: %s\n", __LINE__, #x); return 1; } } while (0)

static const uint8_t MAC[6]  = {0x52,0x54,0x00,0xAA,0xBB,0xCC};
static const uint8_t IP[4]   = {10,0,2,15};
static const uint8_t GW[4]   = {10,0,2,2};
static const uint8_t DNSIP[4]= {10,0,2,3};
static const uint8_t PEER_MAC[6] = {0x52,0x54,0x00,0x11,0x22,0x33};

typedef struct {
    uint8_t  in[16][NET_MAX_FRAME];
    uint16_t in_len[16];
    int      in_n, in_head;
    uint8_t  out[32][NET_MAX_FRAME];
    uint16_t out_len[32];
    int      out_n;
    uint32_t now;
    uint32_t seed;
} loopback;

static int lb_recv(void* ctx, uint8_t* buf, uint16_t cap)
{
    loopback* l = (loopback*)ctx;
    if (l->in_head >= l->in_n) return 0;
    uint16_t n = l->in_len[l->in_head];
    if (n > cap) n = cap;
    memcpy(buf, l->in[l->in_head], n);
    l->in_head++;
    return (int)n;
}
static int lb_send(void* ctx, const uint8_t* frame, uint16_t len)
{
    loopback* l = (loopback*)ctx;
    if (l->out_n >= 32) return -1;
    memcpy(l->out[l->out_n], frame, len);
    l->out_len[l->out_n++] = len;
    return 0;
}
static uint32_t lb_now(void* ctx) { return ((loopback*)ctx)->now; }
static uint32_t lb_rand(void* ctx)
{
    loopback* l = (loopback*)ctx;
    l->seed = l->seed * 1664525u + 1013904223u;
    return l->seed;
}
static net_platform make_plat(loopback* l)
{
    net_platform p;
    p.recv_frame = lb_recv; p.send_frame = lb_send;
    p.now = lb_now; p.rand = lb_rand; p.ctx = l;
    return p;
}
static void inject(loopback* l, const uint8_t* f, uint16_t n)
{
    l->in[l->in_n][0] = 0;
    memcpy(l->in[l->in_n], f, n);
    l->in_len[l->in_n] = n;
    l->in_n++;
}
/* 构造一个对端发来的 IPv4+ICMP echo 应答 */
static void inject_ping_reply(loopback* l, const uint8_t src[4], const uint8_t dst[4],
                              const uint8_t smac[6])
{
    uint8_t f[NET_MAX_FRAME] = {0};
    net_eth* e = (net_eth*)f;
    memcpy(e->dst, MAC, 6); memcpy(e->src, smac, 6);
    e->type = htons(NET_ETH_TYPE_IPV4);
    net_ipv4_build(f, src, dst, NET_PROTO_ICMP, 8 + 4);
    net_icmp_build_echo_request(f, sizeof(f), 34, 4, 0xAB); /* 先构造请求 */
    net_icmp* ic = (net_icmp*)(f + 34);
    ic->type = NET_ICMP_ECHO_REPLY;
    ic->csum = 0;
    ic->csum = htons(net_csum(f + 34, 12));
    inject(l, f, (uint16_t)(14 + 20 + 12));
}

static int test_init(void)
{
    loopback l; memset(&l, 0, sizeof(l)); l.seed = 1;
    net_stack s; net_platform p = make_plat(&l);
    CHECK(net_stack_init(&s, &p, MAC, IP, GW, DNSIP) == 0);
    CHECK(memcmp(s.mac, MAC, 6) == 0);
    CHECK(memcmp(s.ip, IP, 4) == 0);
    printf("test_init PASS\n");
    return 0;
}

static int test_arp_reply(void)
{
    loopback l; memset(&l, 0, sizeof(l)); l.seed = 1;
    net_stack s; net_platform p = make_plat(&l);
    CHECK(net_stack_init(&s, &p, MAC, IP, GW, DNSIP) == 0);
    /* 注入一个 ARP 请求：谁有 GW(10.0.2.2)，告诉 PEER */
    uint8_t arp[NET_MAX_FRAME];
    int n = net_arp_build_request(arp, sizeof(arp), PEER_MAC, GW, IP);
    inject(&l, arp, (uint16_t)n);
    CHECK(net_stack_poll(&s) == 1);
    CHECK(l.out_n == 1); /* 发出 ARP 应答 */
    uint8_t sha[6], spa[4], tha[6], tpa[4]; uint16_t op;
    CHECK(net_arp_parse(l.out[0], l.out_len[0], sha, spa, tha, tpa, &op) == 0);
    CHECK(op == NET_ARP_OP_REPLY);
    CHECK(memcmp(sha, MAC, 6) == 0);
    CHECK(memcmp(spa, IP, 4) == 0);
    /* ARP 缓存学到了 PEER 的 MAC/IP(IP=GW) */
    uint8_t learned[6];
    CHECK(net_arp_lookup(&s, GW, learned) == 0);
    CHECK(memcmp(learned, PEER_MAC, 6) == 0);
    printf("test_arp_reply PASS\n");
    return 0;
}

static int test_ping(void)
{
    loopback l; memset(&l, 0, sizeof(l)); l.seed = 1;
    net_stack s; net_platform p = make_plat(&l);
    CHECK(net_stack_init(&s, &p, MAC, IP, GW, DNSIP) == 0);
    /* 未解析 ARP：ping 会先广播 ARP 请求，再发 ICMP */
    CHECK(net_stack_ping(&s, GW, 4) == 0);
    CHECK(l.out_n == 2);
    /* 注入 echo 应答，poll 处理不应崩溃 */
    inject_ping_reply(&l, GW, IP, PEER_MAC);
    CHECK(net_stack_poll(&s) == 1);
    printf("test_ping PASS\n");
    return 0;
}

static int test_dns(void)
{
    loopback l; memset(&l, 0, sizeof(l)); l.seed = 42;
    net_stack s; net_platform p = make_plat(&l);
    CHECK(net_stack_init(&s, &p, MAC, IP, GW, DNSIP) == 0);
    CHECK(net_stack_resolve(&s, "example.com") == 0);
    CHECK(s.dns_done == 0);
    /* 构造 DNS 应答注入 */
    uint8_t query[512];
    net_dns_build_query(&s.dns_q, query, sizeof(query));
    uint8_t resp[600] = {0};
    memcpy(resp, query, (size_t)net_dns_build_query(&s.dns_q, query, sizeof(query)));
    uint16_t qlen = (uint16_t)net_dns_build_query(&s.dns_q, query, sizeof(query));
    memcpy(resp, query, qlen);
    resp[2] = 0x81; resp[3] = 0x80;
    resp[6] = 0; resp[7] = 1;
    uint16_t off = qlen;
    resp[off++] = 0xC0; resp[off++] = 0x0C;
    resp[off++] = 0; resp[off++] = 1;
    resp[off++] = 0; resp[off++] = 1;
    memset(resp + off, 0, 4); resp[off + 3] = 60; off += 4;
    resp[off++] = 0; resp[off++] = 4;
    const uint8_t answer[4] = {93,184,216,34};
    memcpy(resp + off, answer, 4); off += 4;
    /* 包成 UDP/IP 帧注入 */
    uint8_t f[NET_MAX_FRAME] = {0};
    net_eth* e = (net_eth*)f;
    memcpy(e->dst, MAC, 6); memcpy(e->src, PEER_MAC, 6);
    e->type = htons(NET_ETH_TYPE_IPV4);
    net_ipv4_build(f, DNSIP, IP, NET_PROTO_UDP, (uint16_t)(8 + off));
    net_udp_build(f, DNSIP, IP, 53, 12345, resp, (uint16_t)off);
    inject(&l, f, (uint16_t)(14 + 20 + 8 + off));
    CHECK(net_stack_poll(&s) == 1);
    CHECK(s.dns_done == 1);
    CHECK(memcmp(s.dns_ip, answer, 4) == 0);
    printf("test_dns PASS\n");
    return 0;
}

int main(void)
{
    if (test_init()) return 1;
    if (test_arp_reply()) return 1;
    if (test_ping()) return 1;
    if (test_dns()) return 1;
    printf("ALL STACK TESTS PASS\n");
    return 0;
}
