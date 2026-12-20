/* net/test_frame.c — 帧通道主机侧测试（规范 10 节） */
#include "frame.h"
#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { printf("FAIL %d: %s\n", __LINE__, #x); return 1; } } while (0)

/* 模拟接收方：从队列里持续弹出并喂给重组器 */
static int drain(net_queue* q, net_reassembler* r,
                 uint8_t* out, uint16_t* out_len)
{
    net_msg m;
    int got = 0;
    while (net_queue_pop(q, &m) == NET_OK) {
        got |= net_rx_push(r, &m, out, out_len);
    }
    return got;
}

/* 测试 1：帧长度 — <60 和 >1514 被丢弃并计数 */
static int test_frame_length(void)
{
    net_reassembler r; net_rx_init(&r);
    uint8_t out[NET_FRAME_MAX]; uint16_t out_len = 0;

    /* 短帧 59 字节 */
    uint8_t f[NET_FRAME_MAX]; memset(f, 0xAA, sizeof(f));
    net_msg msgs[NET_FRAME_MAX_MSGS];
    int n = net_frame_split(f, NET_FRAME_MIN - 1, msgs, NET_FRAME_MAX_MSGS);
    CHECK(n == NET_EINVAL);

    /* 重组短帧（手工构造：起始片 len=44 + 后续片 len=15 = 59） */
    net_msg m0 = { NET_MSG_START, 0, 44, {0} };
    memset(m0.data, 0xAA, 44);
    net_msg m1 = { NET_MSG_CONT, NET_MSG_LAST, 15, {0} };
    memset(m1.data, 0xBB, 15);
    CHECK(net_rx_push(&r, &m0, out, &out_len) == 0);
    CHECK(net_rx_push(&r, &m1, out, &out_len) == 0);
    CHECK(r.st.drop_short == 1);

    /* 超帧 1515 字节 → split 拒绝 */
    n = net_frame_split(f, NET_FRAME_MAX + 1, msgs, NET_FRAME_MAX_MSGS);
    CHECK(n == NET_EINVAL);

    /* 手工构造超长帧（最后一片触发 >1514） */
    memset(&r, 0, sizeof(r)); net_rx_init(&r);
    m0.kind = NET_MSG_START; m0.flags = 0; m0.len = 44;
    memset(m0.data, 0xCC, 44);
    CHECK(net_rx_push(&r, &m0, out, &out_len) == 0);
    m1.kind = NET_MSG_CONT; m1.flags = 0; m1.len = 44;
    memset(m1.data, 0xDD, 44);
    /* 连续 push 多片直到溢出：第 34 片后 used=44+44*34=1532>1514，
     * 但溢出检查在 push 时执行，故最后一片带 LAST 才触发 drop_long */
    for (int i = 0; i < 33; i++) CHECK(net_rx_push(&r, &m1, out, &out_len) == 0);
    m1.flags = NET_MSG_LAST;
    CHECK(net_rx_push(&r, &m1, out, &out_len) == 0);
    CHECK(r.st.drop_long >= 1);

    /* 边界帧：恰好 60 和 1514 应成功 */
    memset(&r, 0, sizeof(r)); net_rx_init(&r);
    uint8_t f60[NET_FRAME_MIN]; memset(f60, 0x11, sizeof(f60));
    n = net_frame_split(f60, NET_FRAME_MIN, msgs, NET_FRAME_MAX_MSGS);
    CHECK(n == 2);
    for (int i = 0; i < n; i++) CHECK(net_rx_push(&r, &msgs[i], out, &out_len) >= 0);
    CHECK(r.st.frames_ok == 1);
    CHECK(out_len == NET_FRAME_MIN);
    CHECK(memcmp(out, f60, NET_FRAME_MIN) == 0);

    memset(&r, 0, sizeof(r)); net_rx_init(&r);
    uint8_t f1514[NET_FRAME_MAX]; memset(f1514, 0x22, sizeof(f1514));
    n = net_frame_split(f1514, NET_FRAME_MAX, msgs, NET_FRAME_MAX_MSGS);
    CHECK(n == NET_FRAME_MAX_MSGS);
    for (int i = 0; i < n; i++) CHECK(net_rx_push(&r, &msgs[i], out, &out_len) >= 0);
    CHECK(r.st.frames_ok == 1);
    CHECK(out_len == NET_FRAME_MAX);
    CHECK(memcmp(out, f1514, NET_FRAME_MAX) == 0);

    printf("test_frame_length PASS\n");
    return 0;
}

/* 测试 2：分片重组 — 满长帧经 35 条消息重组后内容一致；
 * 缺最后一片、起始片中途重现、len 非法都使当前帧被丢弃，后续帧不受影响。 */
static int test_reassembly(void)
{
    net_reassembler r; net_rx_init(&r);
    uint8_t out[NET_FRAME_MAX]; uint16_t out_len = 0;

    /* 满长帧 1514 字节，内容按模式填充 */
    uint8_t f[NET_FRAME_MAX];
    for (unsigned i = 0; i < NET_FRAME_MAX; i++) f[i] = (uint8_t)(i * 7 + 3);
    net_msg msgs[NET_FRAME_MAX_MSGS];
    int n = net_frame_split(f, NET_FRAME_MAX, msgs, NET_FRAME_MAX_MSGS);
    CHECK(n == NET_FRAME_MAX_MSGS);
    for (int i = 0; i < n; i++) {
        int rr = net_rx_push(&r, &msgs[i], out, &out_len);
        CHECK(rr >= 0);
        if (i < n - 1) CHECK(rr == 0);
    }
    CHECK(out_len == NET_FRAME_MAX);
    CHECK(memcmp(out, f, NET_FRAME_MAX) == 0);
    CHECK(r.st.frames_ok == 1);

    /* 缺最后一片：下一帧起始片触发 drop_restart，后续帧不受影响 */
    memset(&r, 0, sizeof(r)); net_rx_init(&r);
    uint8_t f2[NET_FRAME_MIN]; memset(f2, 0x33, sizeof(f2));
    net_msg m2[NET_FRAME_MAX_MSGS];
    int n2 = net_frame_split(f2, NET_FRAME_MIN, m2, NET_FRAME_MAX_MSGS);
    CHECK(n2 == 2);
    /* 只发第一片，不发最后一片 */
    CHECK(net_rx_push(&r, &m2[0], out, &out_len) == 0);
    /* 发一个新帧的起始片 → 旧帧被丢弃 */
    uint8_t f3[NET_FRAME_MIN]; memset(f3, 0x44, sizeof(f3));
    net_msg m3[NET_FRAME_MAX_MSGS];
    int n3 = net_frame_split(f3, NET_FRAME_MIN, m3, NET_FRAME_MAX_MSGS);
    CHECK(n3 == 2);
    CHECK(net_rx_push(&r, &m3[0], out, &out_len) == 0);
    CHECK(r.st.drop_restart == 1);
    CHECK(net_rx_push(&r, &m3[1], out, &out_len) == 1);
    CHECK(memcmp(out, f3, NET_FRAME_MIN) == 0);
    CHECK(r.st.frames_ok == 1);

    /* len 为 0：当前帧被丢弃，后续不受影响 */
    memset(&r, 0, sizeof(r)); net_rx_init(&r);
    net_msg bad = { NET_MSG_START, 0, 0, {0} };
    CHECK(net_rx_push(&r, &bad, out, &out_len) == 0);
    CHECK(r.st.drop_len == 1);
    /* 后续帧正常 */
    n3 = net_frame_split(f3, NET_FRAME_MIN, m3, NET_FRAME_MAX_MSGS);
    CHECK(n3 == 2);
    for (int i = 0; i < n3; i++) CHECK(net_rx_push(&r, &m3[i], out, &out_len) >= 0);
    CHECK(r.st.frames_ok == 1);

    /* len > 44 */
    memset(&r, 0, sizeof(r)); net_rx_init(&r);
    net_msg bad2 = { NET_MSG_START, 0, 45, {0} };
    CHECK(net_rx_push(&r, &bad2, out, &out_len) == 0);
    CHECK(r.st.drop_len == 1);

    /* 孤儿后续片 */
    memset(&r, 0, sizeof(r)); net_rx_init(&r);
    net_msg orphan = { NET_MSG_CONT, NET_MSG_LAST, 10, {0} };
    memset(orphan.data, 0x55, 10);
    CHECK(net_rx_push(&r, &orphan, out, &out_len) == 0);
    CHECK(r.st.drop_orphan == 1);

    /* 非法 kind */
    memset(&r, 0, sizeof(r)); net_rx_init(&r);
    net_msg badk = { 9, 0, 10, {0} };
    memset(badk.data, 0x66, 10);
    CHECK(net_rx_push(&r, &badk, out, &out_len) == NET_EPROTO);
    CHECK(r.st.drop_kind == 1);

    printf("test_reassembly PASS\n");
    return 0;
}

/* 测试 3：队列满 — 发送方让出 CPU 后重试，接收方收到完整帧，没有缺片。 */
static int yield_count;

/* yield 回调：排空队列 */
static int drain_yield(void* ctx)
{
    net_queue* q = (net_queue*)ctx;
    net_msg m;
    while (net_queue_pop(q, &m) == NET_OK) { }
    return 0;
}

static int test_queue_full(void)
{
    net_queue q; net_queue_init(&q);
    net_reassembler r; net_rx_init(&r);
    uint8_t out[NET_FRAME_MAX]; uint16_t out_len = 0;
    yield_count = 0;

    /* 填满队列 */
    net_msg m = { NET_MSG_START, 0, 44, {0} };
    memset(m.data, 0x77, 44);
    for (unsigned i = 0; i < NET_QUEUE_DEPTH; i++)
        CHECK(net_queue_push(&q, &m) == NET_OK);
    CHECK(net_queue_push(&q, &m) == NET_EAGAIN);

    /* 发送一帧：队列满 → yield → 接收方先排空，然后发送成功 */
    uint8_t f[NET_FRAME_MIN]; memset(f, 0x88, sizeof(f));
    /* 模拟：发送方先尝试，队列满时 yield，然后接收方排空，再重试 */
    net_msg msgs[NET_FRAME_MAX_MSGS];
    int n = net_frame_split(f, NET_FRAME_MIN, msgs, NET_FRAME_MAX_MSGS);
    CHECK(n == 2);
    /* 队列满，第一片推不进去 */
    CHECK(net_queue_push(&q, &msgs[0]) == NET_EAGAIN);
    /* 接收方排空队列 */
    CHECK(drain(&q, &r, out, &out_len) == 0);
    CHECK(q.count == 0);
    /* 重试：两片都推进去 */
    for (int i = 0; i < n; i++) CHECK(net_queue_push(&q, &msgs[i]) == NET_OK);
    /* 接收方取出 */
    CHECK(drain(&q, &r, out, &out_len) == 1);
    CHECK(out_len == NET_FRAME_MIN);
    CHECK(memcmp(out, f, NET_FRAME_MIN) == 0);
    CHECK(r.st.frames_ok == 1);
    /* 没有缺片：队列里两条消息都到了 */
    CHECK(q.count == 0);

    /* net_frame_send 在队列满时自动 yield 重试 */
    net_queue q2; net_queue_init(&q2);
    /* 填满 30 条，剩 2 条空间，帧需要 2 条 → 第一次推第 0 片成功，第 1 片 EAGAIN */
    for (int i = 0; i < 30; i++) {
        net_msg mm = { NET_MSG_START, 0, 44, {0} };
        memset(mm.data, 0x99, 44);
        CHECK(net_queue_push(&q2, &mm) == NET_OK);
    }
    yield_count = 0;
    /* yield 回调里排空队列 */
    int sent = net_frame_send(&q2, f, NET_FRAME_MIN, drain_yield, &q2, 100);
    CHECK(sent == 2);

    printf("test_queue_full PASS\n");
    return 0;
}

int main(void)
{
    if (test_frame_length()) return 1;
    if (test_reassembly()) return 1;
    if (test_queue_full()) return 1;
    printf("ALL FRAME TESTS PASS\n");
    return 0;
}
