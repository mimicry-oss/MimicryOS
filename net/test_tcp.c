/* net/test_tcp.c — TCP 客户端主机侧测试（规范 10 节）
 * 用一个模拟对端：捕获发出的帧，检查握手/传输/关闭，并回送对应应答。
 */
#include "tcp.h"
#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { printf("FAIL %d: %s\n", __LINE__, #x); return 1; } } while (0)

static const uint8_t LOCAL_IP[4]  = {10,0,2,15};
static const uint8_t REMOTE_IP[4] = {10,0,2,2};

/* 帧捕获 */
typedef struct {
    uint8_t  frames[16][NET_MAX_FRAME];
    uint16_t lens[16];
    int      n;
} capture;

static int cap_send(void* ctx, const uint8_t* frame, uint16_t len)
{
    capture* c = (capture*)ctx;
    if (c->n >= 16) return -1;
    memcpy(c->frames[c->n], frame, len);
    c->lens[c->n] = len;
    c->n++;
    return 0;
}

/* 从捕获的帧里解析出 TCP 段 */
static int cap_last_tcp(capture* c, net_tcp_seg* seg)
{
    if (c->n == 0) return -1;
    uint8_t proto, src[4], dst[4]; uint16_t off, plen;
    const uint8_t* f = c->frames[c->n - 1];
    if (net_ipv4_parse(f, c->lens[c->n - 1], &proto, src, dst, &off, &plen) < 0)
        return -1;
    if (proto != NET_PROTO_TCP) return -1;
    return net_tcp_parse(f, off, plen, seg);
}

/* 构造一个对端发来的段，喂给 pcb。
 * 用本地地址作为"远端"，远端地址作为"本地"，使校验和只需构造不需解析源 MAC。 */
static int feed(net_tcp_pcb* pcb, uint32_t seq, uint32_t ack, uint8_t flags,
                const void* data, uint16_t data_len)
{
    uint8_t frame[NET_MAX_FRAME] = {0};
    uint16_t total = net_tcp_build(frame, REMOTE_IP, LOCAL_IP,
                                   pcb->remote_port, pcb->local_port,
                                   seq, ack, flags, data, data_len);
    uint8_t proto, src[4], dst[4]; uint16_t off, plen;
    if (net_ipv4_parse(frame, total, &proto, src, dst, &off, &plen) < 0) return -1;
    net_tcp_seg seg;
    if (net_tcp_parse(frame, off, plen, &seg) < 0) return -1;
    return net_tcp_input(pcb, &seg);
}

/* 测试 1：三次握手建立（规范 10 节 TCP 建立） */
static int test_handshake(void)
{
    capture cap; memset(&cap, 0, sizeof(cap));
    net_tcp_pcb pcb;
    net_tcp_init(&pcb, LOCAL_IP, REMOTE_IP, 40000, 80, 0x1000, cap_send, &cap);

    CHECK(net_tcp_connect(&pcb, 0) == TCP_OK);
    CHECK(pcb.state == TCP_SYN_SENT);
    CHECK(cap.n == 1);
    net_tcp_seg seg;
    CHECK(cap_last_tcp(&cap, &seg) == 0);
    CHECK(seg.flags == NET_TCP_SYN);
    CHECK(seg.seq == 0x1000);

    /* 对端回 SYN+ACK：seq=0x5000, ack=0x1001 */
    CHECK(feed(&pcb, 0x5000, 0x1001, NET_TCP_SYN | NET_TCP_ACK, 0, 0) == TCP_OK);
    CHECK(pcb.state == TCP_ESTABLISHED);
    CHECK(pcb.rcv_nxt == 0x5001);
    CHECK(cap.n == 2); /* 发出的 ACK */
    CHECK(cap_last_tcp(&cap, &seg) == 0);
    CHECK(seg.flags == NET_TCP_ACK);
    CHECK(seg.seq == 0x1001);
    CHECK(seg.ack == 0x5001);
    printf("test_handshake PASS\n");
    return 0;
}

/* 测试 2：数据传输超过一个 MSS（分多次发），内容一致；重传 */
static int test_transfer(void)
{
    capture cap; memset(&cap, 0, sizeof(cap));
    net_tcp_pcb pcb;
    net_tcp_init(&pcb, LOCAL_IP, REMOTE_IP, 40001, 80, 0x2000, cap_send, &cap);
    CHECK(net_tcp_connect(&pcb, 0) == TCP_OK);
    CHECK(feed(&pcb, 0x6000, 0x2001, NET_TCP_SYN | NET_TCP_ACK, 0, 0) == TCP_OK);

    /* 分两次发送，每次 < MSS，累计 > MSS */
    uint8_t data1[100], data2[100];
    for (int i = 0; i < 100; i++) { data1[i] = (uint8_t)i; data2[i] = (uint8_t)(255 - i); }
    CHECK(net_tcp_send(&pcb, data1, 100) == TCP_OK);
    net_tcp_arm_retrans(&pcb, 0);
    /* 对端 ACK 第一段 */
    CHECK(feed(&pcb, 0x6001, 0x2001 + 100, NET_TCP_ACK, 0, 0) == TCP_OK);
    CHECK(pcb.snd_una == 0x2001 + 100);
    CHECK(pcb.tx_valid == 0);

    CHECK(net_tcp_send(&pcb, data2, 100) == TCP_OK);
    net_tcp_arm_retrans(&pcb, 0);
    /* 失 ACK → 超时重传 */
    CHECK(net_tcp_tick(&pcb, 0) == TCP_OK); /* 未到期 */
    CHECK(cap.n == 4); /* SYN, ACK, seg1, seg2 */
    CHECK(net_tcp_tick(&pcb, NET_TCP_RTO_TICKS + 1) == TCP_OK);
    CHECK(cap.n == 5); /* 重传 seg2 */
    net_tcp_seg seg;
    CHECK(cap_last_tcp(&cap, &seg) == 0);
    CHECK(seg.data_len == 100);
    CHECK(memcmp(seg.data, data2, 100) == 0);

    /* 接收超过一个 MSS 的数据：两次喂入，rx_buf 累加 */
    CHECK(feed(&pcb, 0x6001, 0x2001 + 200, NET_TCP_ACK, data1, 100) == TCP_OK);
    CHECK(feed(&pcb, 0x6001 + 100, 0x2001 + 200, NET_TCP_ACK, data2, 100) == TCP_OK);
    CHECK(pcb.rx_len == 200);
    CHECK(memcmp(pcb.rx_buf, data1, 100) == 0);
    CHECK(memcmp(pcb.rx_buf + 100, data2, 100) == 0);
    printf("test_transfer PASS\n");
    return 0;
}

/* 测试 3：四次挥手（规范 10 节 TCP 关闭） */
static int test_close(void)
{
    capture cap; memset(&cap, 0, sizeof(cap));
    net_tcp_pcb pcb;
    net_tcp_init(&pcb, LOCAL_IP, REMOTE_IP, 40002, 80, 0x3000, cap_send, &cap);
    CHECK(net_tcp_connect(&pcb, 0) == TCP_OK);
    CHECK(feed(&pcb, 0x7000, 0x3001, NET_TCP_SYN | NET_TCP_ACK, 0, 0) == TCP_OK);

    /* 主动关闭：发 FIN */
    CHECK(net_tcp_close(&pcb) == TCP_OK);
    CHECK(pcb.state == TCP_FIN_WAIT_1);
    net_tcp_seg seg;
    CHECK(cap_last_tcp(&cap, &seg) == 0);
    CHECK(seg.flags == (NET_TCP_FIN | NET_TCP_ACK));

    /* 对端回 ACK → FIN_WAIT_2 */
    CHECK(feed(&pcb, 0x7001, 0x3003, NET_TCP_ACK, 0, 0) == TCP_OK);
    CHECK(pcb.state == TCP_FIN_WAIT_2);

    /* 对端发 FIN → TIME_WAIT，回 ACK */
    CHECK(feed(&pcb, 0x7001, 0x3003, NET_TCP_FIN | NET_TCP_ACK, 0, 0) == TCP_OK);
    CHECK(pcb.state == TCP_TIME_WAIT);
    CHECK(cap_last_tcp(&cap, &seg) == 0);
    CHECK(seg.flags == NET_TCP_ACK);

    /* 对端直接断开（RST）→ TCP_ERROR */
    net_tcp_pcb pcb2;
    capture cap2; memset(&cap2, 0, sizeof(cap2));
    net_tcp_init(&pcb2, LOCAL_IP, REMOTE_IP, 40003, 80, 0x4000, cap_send, &cap2);
    CHECK(net_tcp_connect(&pcb2, 0) == TCP_OK);
    CHECK(feed(&pcb2, 0x8000, 0x4001, NET_TCP_SYN | NET_TCP_ACK, 0, 0) == TCP_OK);
    CHECK(feed(&pcb2, 0, 0, NET_TCP_RST, 0, 0) == TCP_ERST);
    CHECK(pcb2.state == TCP_ERROR);
    printf("test_close PASS\n");
    return 0;
}

/* 测试 4：重传超上限 → 超时（规范 6 节重传 5 次） */
static int test_retrans_limit(void)
{
    capture cap; memset(&cap, 0, sizeof(cap));
    net_tcp_pcb pcb;
    net_tcp_init(&pcb, LOCAL_IP, REMOTE_IP, 40004, 80, 0x5000, cap_send, &cap);
    CHECK(net_tcp_connect(&pcb, 0) == TCP_OK);
    uint32_t now = 0;
    for (unsigned i = 0; i < NET_TCP_MAX_RETRANS; i++) {
        now += (NET_TCP_RTO_TICKS << (i + 1)) + 1;
        CHECK(net_tcp_tick(&pcb, now) == TCP_OK);
    }
    now += (NET_TCP_RTO_TICKS << (NET_TCP_MAX_RETRANS + 1)) + 1;
    CHECK(net_tcp_tick(&pcb, now) == TCP_ETIMEOUT);
    CHECK(pcb.state == TCP_ERROR);
    printf("test_retrans_limit PASS\n");
    return 0;
}

int main(void)
{
    if (test_handshake()) return 1;
    if (test_transfer()) return 1;
    if (test_close()) return 1;
    if (test_retrans_limit()) return 1;
    printf("ALL TCP TESTS PASS\n");
    return 0;
}
