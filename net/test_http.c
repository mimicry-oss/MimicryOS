/* net/test_http.c — HTTP GET 端到端主机测试（规范第 10 节 HTTP 条目）
 * 用一个脚本化对端：根据发出的帧动态生成 SYN+ACK / 数据 / FIN，
 * 驱动 net_stack_http_get 走完 DNS→TCP→GET→收响应→关闭。
 */
#include "stack.h"
#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { printf("FAIL %d: %s\n", __LINE__, #x); return 1; } } while (0)

static const uint8_t MAC[6]   = {0x52,0x54,0x00,0xAA,0xBB,0xCC};
static const uint8_t IP[4]    = {10,0,2,15};
static const uint8_t GW[4]    = {10,0,2,2};
static const uint8_t DNSIP[4] = {10,0,2,3};
static const uint8_t SRV[4]   = {93,184,216,34};
static const uint8_t SRV_MAC[6] = {0x52,0x54,0x00,0x11,0x22,0x33};

typedef struct {
    uint32_t now;
    uint32_t seed;
    uint8_t  pending[8][NET_MAX_FRAME];
    uint16_t pending_len[8];
    int      p_n, p_head;
    /* TCP 服务端状态 */
    uint32_t peer_seq;
    uint32_t peer_ack;
    uint16_t peer_port;
    uint16_t local_port;
    int      handshake_done;
    int      data_sent;
    int      fin_sent;
    const char* body;
} session;

static void queue(session* s, const uint8_t* f, uint16_t n)
{
    s->pending[s->p_n][0] = 0;
    memcpy(s->pending[s->p_n], f, n);
    s->pending_len[s->p_n] = n;
    s->p_n++;
}

/* 构造对端 TCP 帧（IP+TCP，以太网头由接收方忽略） */
static void emit_tcp(session* s, uint32_t seq, uint32_t ack, uint8_t flags,
                     const void* data, uint16_t dlen)
{
    uint8_t f[NET_MAX_FRAME] = {0};
    net_eth* e = (net_eth*)f;
    memcpy(e->dst, MAC, 6); memcpy(e->src, SRV_MAC, 6);
    e->type = htons(NET_ETH_TYPE_IPV4);
    net_tcp_build(f, SRV, IP, s->peer_port, s->local_port, seq, ack, flags, data, dlen);
    queue(s, f, (uint16_t)(14 + 20 + 20 + dlen));
}

static int s_recv(void* ctx, uint8_t* buf, uint16_t cap)
{
    session* s = (session*)ctx;
    if (s->p_head >= s->p_n) return 0;
    uint16_t n = s->pending_len[s->p_head];
    if (n > cap) n = cap;
    memcpy(buf, s->pending[s->p_head], n);
    s->p_head++;
    return (int)n;
}

/* 发帧钩子：嗅探发出的帧，驱动服务端状态机 */
static int s_send(void* ctx, const uint8_t* frame, uint16_t len)
{
    session* s = (session*)ctx;
    uint16_t type = net_eth_parse(frame, len);
    if (type == htons(NET_ETH_TYPE_ARP)) return 0;

    uint8_t proto, src[4], dst[4]; uint16_t off, plen;
    if (net_ipv4_parse(frame, len, &proto, src, dst, &off, &plen) < 0) return 0;
    if (proto == NET_PROTO_UDP) {
        /* DNS 查询 → 应答 */
        uint16_t qoff = off + 8, qlen = (uint16_t)(plen - 8);
        uint8_t resp[400]; uint16_t rlen = 0;
        /* 复制 question */
        uint16_t copy = qlen < (uint16_t)sizeof(resp) - 32 ? qlen : (uint16_t)sizeof(resp) - 32;
        memcpy(resp, frame + qoff, copy); rlen = copy;
        resp[2] = 0x81; resp[3] = 0x80; resp[6] = 0; resp[7] = 1;
        uint16_t o = rlen;
        resp[o++]=0xC0; resp[o++]=0x0C;
        resp[o++]=0; resp[o++]=1; resp[o++]=0; resp[o++]=1;
        memset(resp+o,0,4); resp[o+3]=60; o+=4;
        resp[o++]=0; resp[o++]=4;
        memcpy(resp+o, SRV, 4); o+=4;
        uint8_t f[NET_MAX_FRAME]={0};
        net_eth* e=(net_eth*)f; memcpy(e->dst,MAC,6); memcpy(e->src,SRV_MAC,6);
        e->type=htons(NET_ETH_TYPE_IPV4);
        net_ipv4_build(f, DNSIP, IP, NET_PROTO_UDP, (uint16_t)(8+o));
        net_udp_build(f, DNSIP, IP, 53, 12345, resp, o);
        queue(s, f, (uint16_t)(14+20+8+o));
        return 0;
    }
    if (proto != NET_PROTO_TCP) return 0;
    net_tcp_seg seg;
    if (net_tcp_parse(frame, off, plen, &seg) != 0) return 0;
    const net_tcp* th = (const net_tcp*)(frame + off);
    s->local_port = ntohs(th->sport);
    s->peer_port = ntohs(th->dport);

    if (seg.flags & NET_TCP_SYN) {
        /* SYN → SYN+ACK */
        s->peer_seq = 0x5000;
        s->peer_ack = seg.seq + 1;
        emit_tcp(s, s->peer_seq, s->peer_ack, NET_TCP_SYN|NET_TCP_ACK, 0, 0);
        return 0;
    }
    if (!s->handshake_done && (seg.flags & NET_TCP_ACK)) {
        /* 三次握手完成 → 立即发 HTTP 响应数据 */
        s->handshake_done = 1;
        s->peer_ack = seg.seq;
        if (!s->data_sent) {
            s->data_sent = 1;
            const char resp[] = "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhello";
            emit_tcp(s, s->peer_seq+1, s->peer_ack, NET_TCP_PSH|NET_TCP_ACK,
                     resp, (uint16_t)(sizeof(resp)-1));
            s->peer_seq += 1 + (uint32_t)(sizeof(resp)-1);
        }
        return 0;
    }
    if (seg.flags & NET_TCP_FIN) {
        if (!s->fin_sent) {
            s->fin_sent = 1;
            emit_tcp(s, s->peer_seq, s->peer_ack, NET_TCP_FIN|NET_TCP_ACK, 0, 0);
        }
    }
    return 0;
}

static uint32_t s_now(void* ctx) { ((session*)ctx)->now += 5; return ((session*)ctx)->now; }
static uint32_t s_rand(void* ctx)
{
    session* s = (session*)ctx;
    s->seed = s->seed * 1664525u + 1013904223u;
    return s->seed;
}

static int test_http_get(void)
{
    session s; memset(&s, 0, sizeof(s)); s.seed = 7;
    net_platform p;
    p.recv_frame = s_recv; p.send_frame = s_send;
    p.now = s_now; p.rand = s_rand; p.ctx = &s;
    net_stack st;
    CHECK(net_stack_init(&st, &p, MAC, IP, GW, DNSIP) == 0);

    uint8_t body[128] = {0};
    net_http_result res;
    int r = net_stack_http_get(&st, "example.com", "/index.html", body, sizeof(body), &res);
    if (r != 0) printf("  http_get returned %d\n", r);
    CHECK(r == 0);
    CHECK(res.status_code == 200);
    CHECK(res.body_len == 5);
    CHECK(memcmp(body, "hello", 5) == 0);
    printf("test_http_get PASS\n");
    return 0;
}

int main(void)
{
    if (test_http_get()) return 1;
    printf("ALL HTTP TESTS PASS\n");
    return 0;
}
