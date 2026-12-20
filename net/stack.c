/* net/stack.c — 协议栈服务核心（规范 5.1 / 8 / 10 节） */
#include "stack.h"
#include <string.h>
#include <stdio.h>

/* TCP 回调上下文：把 net_stack 传给发帧函数 */
typedef struct { net_stack* s; } tcp_ctx;

static int stack_tcp_send(void* ctx, const uint8_t* frame, uint16_t len)
{
    tcp_ctx* c = (tcp_ctx*)ctx;
    /* tcp.c 构造的帧从 14 字节偏移（以太网头）开始填，但以太网头本身是空的，
     * 这里补上目标 MAC/源 MAC/ethertype。 */
    uint8_t f[NET_MAX_FRAME];
    memcpy(f, frame, len);
    net_eth* e = (net_eth*)f;
    memcpy(e->src, c->s->mac, 6);
    if (c->s->gateway_mac_valid) memcpy(e->dst, c->s->gw_mac, 6);
    else memset(e->dst, 0xFF, 6);
    e->type = htons(NET_ETH_TYPE_IPV4);
    return c->s->plat.send_frame(c->s->plat.ctx, f, len);
}

int net_stack_init(net_stack* s, const net_platform* plat,
                   const uint8_t mac[6], const uint8_t ip[4],
                   const uint8_t gateway[4], const uint8_t dns[4])
{
    if (!s || !plat || !mac || !ip || !gateway || !dns) return -1;
    memset(s, 0, sizeof(*s));
    s->plat = *plat;
    memcpy(s->mac, mac, 6);
    memcpy(s->ip, ip, 4);
    memcpy(s->gateway, gateway, 4);
    memcpy(s->dns_server, dns, 4);
    net_rx_init(&s->rx);
    /* TCP 回调上下文用静态指针：v1 单连接，用 stack 自身承载 ctx */
    net_tcp_init(&s->tcp, s->ip, ip, 0, 0, 0, 0, 0);
    return 0;
}

int net_arp_lookup(net_stack* s, const uint8_t ip[4], uint8_t mac[6])
{
    if (!s) return -1;
    for (unsigned i = 0; i < NET_ARP_CACHE; i++)
        if (s->arp[i].used && memcmp(s->arp[i].ip, ip, 4) == 0) {
            memcpy(mac, s->arp[i].mac, 6);
            return 0;
        }
    return -1;
}

static void arp_learn(net_stack* s, const uint8_t ip[4], const uint8_t mac[6])
{
    for (unsigned i = 0; i < NET_ARP_CACHE; i++)
        if (s->arp[i].used && memcmp(s->arp[i].ip, ip, 4) == 0) {
            memcpy(s->arp[i].mac, mac, 6);
            s->arp[i].expiry = s->plat.now(s->plat.ctx) + 3000;
            return;
        }
    for (unsigned i = 0; i < NET_ARP_CACHE; i++)
        if (!s->arp[i].used) {
            s->arp[i].used = 1;
            memcpy(s->arp[i].ip, ip, 4);
            memcpy(s->arp[i].mac, mac, 6);
            s->arp[i].expiry = s->plat.now(s->plat.ctx) + 3000;
            return;
        }
}

int net_stack_send_eth(net_stack* s, const uint8_t* payload, uint16_t len,
                       uint16_t ethertype, const uint8_t dst_mac[6])
{
    if (!s || !payload || len > NET_MAX_FRAME - 14) return -1;
    uint8_t f[NET_MAX_FRAME];
    net_eth* e = (net_eth*)f;
    memcpy(e->dst, dst_mac, 6);
    memcpy(e->src, s->mac, 6);
    e->type = htons(ethertype);
    memcpy(f + 14, payload, len);
    uint16_t total = (uint16_t)(14 + len);
    if (total < NET_MIN_FRAME) {
        memset(f + total, 0, NET_MIN_FRAME - total);
        total = NET_MIN_FRAME;
    }
    return s->plat.send_frame(s->plat.ctx, f, total);
}

static void handle_arp(net_stack* s, const uint8_t* frame, uint16_t len)
{
    uint8_t sha[6], spa[4], tha[6], tpa[4]; uint16_t op;
    if (net_arp_parse(frame, len, sha, spa, tha, tpa, &op) != 0) return;
    arp_learn(s, spa, sha);
    if (op == NET_ARP_OP_REQ && memcmp(tpa, s->ip, 4) == 0) {
        uint8_t reply[NET_MAX_FRAME];
        int n = net_arp_build_reply(reply, sizeof(reply), s->mac, s->ip, sha, spa);
        if (n > 0) s->plat.send_frame(s->plat.ctx, reply, (uint16_t)n);
    }
}

/* 处理 IP 包，返回 1 表示被 TCP 层消费 */
static int handle_ipv4(net_stack* s, const uint8_t* frame, uint16_t len)
{
    uint8_t proto, src[4], dst[4]; uint16_t off, plen;
    int r = net_ipv4_parse(frame, len, &proto, src, dst, &off, &plen);
    if (r < 0) return 0;                 /* 畸形/分片/校验和错误：丢弃 */
    if (memcmp(dst, s->ip, 4) != 0) return 0;

    if (proto == NET_PROTO_ICMP) {
        if (plen >= 8 && frame[off] == NET_ICMP_ECHO_REQ) {
            uint8_t resp[NET_MAX_FRAME];
            memcpy(resp, frame, len);
            if (net_icmp_build_echo_reply(resp, sizeof(resp), off, plen) == 0)
                s->plat.send_frame(s->plat.ctx, resp, len);
        }
        return 0;
    }
    if (proto == NET_PROTO_UDP) {
        uint16_t sport, dport, doff, dlen;
        if (net_udp_parse(frame, off, plen, &sport, &dport, &doff, &dlen) != 0) return 0;
        if (s->dns_done || dport != 12345) return 0;
        /* DNS 应答：交给 dns 解析 */
        uint8_t ip[4];
        if (net_dns_parse_answer(&s->dns_q, frame + doff, dlen, ip) == 0) {
            memcpy(s->dns_ip, ip, 4);
            s->dns_done = 1;
        }
        return 0;
    }
    if (proto == NET_PROTO_TCP) {
        net_tcp_seg seg;
        if (net_tcp_parse(frame, off, plen, &seg) != 0) return 0;
        const net_tcp* th = (const net_tcp*)(frame + off);
        uint16_t dport = ntohs(th->dport);
        /* [fix] 多 socket: 回调按 dport 路由到对应 pcb (netstack_main) */
        if (s->tcp_route_fn) {
            return s->tcp_route_fn(s->tcp_route_ctx, frame, off, plen, &seg, dport);
        }
        if (dport != s->tcp.local_port) return 0;
        net_tcp_input(&s->tcp, &seg);
        return 1;
    }
    return 0;
}

int net_stack_poll(net_stack* s)
{
    if (!s) return 0;
    uint8_t frame[NET_MAX_FRAME];
    int processed = 0;
    /* 收帧上限：防止无调度死循环（规范 7 节红线 1） */
    for (int i = 0; i < 32; i++) {
        int n = s->plat.recv_frame(s->plat.ctx, frame, sizeof(frame));
        if (n <= 0) break;
        processed++;
        uint16_t type = net_eth_parse(frame, (uint16_t)n);
        /* [debug] 帧类型: A=ARP I=IPv4 ?=其他 (dbg_hook 由平台注入) */
        if (s->dbg_hook) s->dbg_hook(s->dbg_ctx, (type == htons(NET_ETH_TYPE_ARP)) ? 'A' : (type == htons(NET_ETH_TYPE_IPV4)) ? 'I' : '?');
        if (type == htons(NET_ETH_TYPE_ARP)) handle_arp(s, frame, (uint16_t)n);
        else if (type == htons(NET_ETH_TYPE_IPV4)) handle_ipv4(s, frame, (uint16_t)n);
    }
    /* TCP 超时/重传 */
    net_tcp_tick(&s->tcp, s->plat.now(s->plat.ctx));
    return processed;
}

int net_stack_ping(net_stack* s, const uint8_t ip[4], uint16_t payload_len)
{
    if (!s || !ip || payload_len > 512) return -1;
    uint8_t gwmac[6];
    if (net_arp_lookup(s, ip, gwmac) != 0) {
        /* 未命中：广播 ARP 请求 */
        uint8_t arp[NET_MAX_FRAME];
        int n = net_arp_build_request(arp, sizeof(arp), s->mac, s->ip, ip);
        if (n > 0) s->plat.send_frame(s->plat.ctx, arp, (uint16_t)n);
        memset(gwmac, 0xFF, 6);
    }
    uint8_t f[NET_MAX_FRAME] = {0};
    net_ipv4_build(f, s->ip, ip, NET_PROTO_ICMP, (uint16_t)(8 + payload_len));
    net_icmp_build_echo_request(f, sizeof(f), 34, payload_len, 0xAB);
    return net_stack_send_eth(s, f + 14, (uint16_t)(20 + 8 + payload_len),
                              NET_ETH_TYPE_IPV4, gwmac);
}

int net_stack_resolve(net_stack* s, const char* name)
{
    if (!s || !name) return -1;
    uint16_t txid = (uint16_t)(s->plat.rand(s->plat.ctx) & 0xFFFFu);
    if (net_dns_init(&s->dns_q, name, txid) != 0) return -1;
    s->dns_done = 0;
    memset(s->dns_ip, 0, 4);
    uint8_t query[512];
    int qlen = net_dns_build_query(&s->dns_q, query, sizeof(query));
    if (qlen < 0) return -1;
    uint8_t gwmac[6];
    if (net_arp_lookup(s, s->dns_server, gwmac) != 0) {
        uint8_t arp[NET_MAX_FRAME];
        int n = net_arp_build_request(arp, sizeof(arp), s->mac, s->ip, s->dns_server);
        if (n > 0) s->plat.send_frame(s->plat.ctx, arp, (uint16_t)n);
        memset(gwmac, 0xFF, 6);
    }
    /* 用 UDP 源端口 12345 标记 DNS 查询（简化，规范允许端口由协议栈选择） */
    uint8_t f[NET_MAX_FRAME] = {0};
    net_ipv4_build(f, s->ip, s->dns_server, NET_PROTO_UDP, (uint16_t)(8 + qlen));
    net_udp_build(f, s->ip, s->dns_server, 40000, 12345, query, (uint16_t)qlen);
    return net_stack_send_eth(s, f + 14, (uint16_t)(20 + 8 + qlen),
                              NET_ETH_TYPE_IPV4, gwmac);
}

int net_stack_http_get(net_stack* s, const char* host, const char* path,
                       uint8_t* out, uint16_t cap, net_http_result* result)
{
    if (!s || !host || !path || !out || !result) return -1;
    memset(result, 0, sizeof(*result));
    /* 1) 解析域名（规范 5.1 DNS） */
    if (net_stack_resolve(s, host) != 0) return -2;
    uint32_t deadline = s->plat.now(s->plat.ctx) + 3000;
    while (!s->dns_done && s->plat.now(s->plat.ctx) < deadline) {
        net_stack_poll(s);
    }
    if (!s->dns_done) return -3;             /* DNS 超时 */

    /* 2) TCP 连接（规范 5.1 客户端） */
    uint16_t port = (uint16_t)(49152 + (s->plat.rand(s->plat.ctx) & 0x0FFFu));
    uint32_t iss = s->plat.rand(s->plat.ctx);
    /* 回调上下文: 放在 net_stack 内 (不依赖静态存储, 规范 §8) */
    s->tcp_ctx.s = s;
    s->tcp.send_fn = stack_tcp_send;
    s->tcp.send_ctx = &s->tcp_ctx;
    memcpy(s->tcp.remote_ip, s->dns_ip, 4);
    s->tcp.local_port = port;
    s->tcp.remote_port = 80;
    s->tcp.iss = iss;
    s->tcp.snd_nxt = iss;
    s->tcp.snd_una = iss;
    s->tcp.state = TCP_CLOSED;
    if (net_tcp_connect(&s->tcp, s->plat.now(s->plat.ctx)) != TCP_OK) return -4;
    deadline = s->plat.now(s->plat.ctx) + 3000;
    while (s->tcp.state != TCP_ESTABLISHED && s->plat.now(s->plat.ctx) < deadline) {
        net_stack_poll(s);
    }
    if (s->tcp.state != TCP_ESTABLISHED) return -5;

    /* 3) 发 HTTP GET */
    char req[512];
    int rlen = snprintf(req, sizeof(req),
                        "GET %s HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n\r\n",
                        path, host);
    if (rlen <= 0 || rlen > (int)sizeof(req)) return -6;
    if (net_tcp_send(&s->tcp, req, (uint16_t)rlen) != TCP_OK) return -7;
    net_tcp_arm_retrans(&s->tcp, s->plat.now(s->plat.ctx));

    /* 4) 收响应（简化：收满或超时后从 rx_buf 提取 body） */
    deadline = s->plat.now(s->plat.ctx) + 5000;
    while (s->plat.now(s->plat.ctx) < deadline) {
        net_stack_poll(s);
        if (s->tcp.state == TCP_CLOSE_WAIT || s->tcp.state == TCP_TIME_WAIT) break;
    }
    /* 解析 HTTP 状态行 */
    if (s->tcp.rx_len < 12) return -8;
    if (memcmp(s->tcp.rx_buf, "HTTP/1.1 ", 9) != 0) return -9;
    result->status_code = (uint8_t)((s->tcp.rx_buf[9] - '0') * 100 +
                                     (s->tcp.rx_buf[10] - '0') * 10 +
                                     (s->tcp.rx_buf[11] - '0'));
    /* 找 \r\n\r\n 后的 body */
    uint16_t i = 0;
    for (; i + 4 <= s->tcp.rx_len; i++)
        if (memcmp(s->tcp.rx_buf + i, "\r\n\r\n", 4) == 0) { i += 4; break; }
    uint16_t blen = (uint16_t)(s->tcp.rx_len - i);
    if (blen > cap) blen = cap;
    memcpy(out, s->tcp.rx_buf + i, blen);
    result->body_len = blen;
    return 0;
}
