/* net/frame.c — 帧通道分片与重组（规范 4.2 / 10 节） */
#include "frame.h"
#include <string.h>

/* ---------- 发送侧：帧 → 消息序列 ---------- */

int net_frame_split(const uint8_t* frame, uint16_t len,
                    net_msg* out, uint16_t out_cap)
{
    if (!frame || !out || len < NET_FRAME_MIN || len > NET_FRAME_MAX)
        return NET_EINVAL;

    uint16_t nmsgs = (uint16_t)((len + NET_MSG_DATA_MAX - 1u) / NET_MSG_DATA_MAX);
    if (nmsgs > NET_FRAME_MAX_MSGS) return NET_EINVAL;
    if (nmsgs > out_cap) return NET_EFULL;

    uint16_t off = 0;
    for (uint16_t i = 0; i < nmsgs; i++) {
        net_msg* m = &out[i];
        uint16_t chunk = (uint16_t)(len - off);
        if (chunk > NET_MSG_DATA_MAX) chunk = NET_MSG_DATA_MAX;

        m->kind = (i == 0) ? NET_MSG_START : NET_MSG_CONT;
        m->flags = 0;
        if (off + chunk >= len) m->flags |= NET_MSG_LAST;
        m->len = chunk;
        memcpy(m->data, frame + off, chunk);
        off = (uint16_t)(off + chunk);
    }
    return (int)nmsgs;
}

/* ---------- 接收侧：消息序列 → 帧 ---------- */

void net_rx_init(net_reassembler* r)
{
    if (!r) return;
    memset(r, 0, sizeof(*r));
}

int net_rx_push(net_reassembler* r, const net_msg* m,
                uint8_t* out, uint16_t* out_len)
{
    if (!r || !m || !out || !out_len) return NET_EINVAL;

    switch (m->kind) {
    case NET_MSG_CTRL_REQ:
    case NET_MSG_CTRL_RESP:
        /* 控制消息不参与帧重组，交由调用方处理。 */
        return 0;

    case NET_MSG_START:
        if (r->active) {
            /* 拼接中收到新的起始片：丢弃已拼接部分并计数。 */
            r->st.drop_restart++;
        }
        r->active = 1;
        r->used = 0;
        /* 立即把本片的 data 放入缓冲区（显式 fallthrough，规范 4.2 起始片也携带数据） */
        /* fallthrough */
    case NET_MSG_CONT:
        if (!r->active) { r->st.drop_orphan++; return 0; }

        if (m->len == 0 || m->len > NET_MSG_DATA_MAX) {
            r->st.drop_len++;
            r->active = 0; r->used = 0;
            return 0;
        }
        if ((uint32_t)r->used + m->len > NET_FRAME_MAX) {
            r->st.drop_long++;
            r->active = 0; r->used = 0;
            return 0;
        }

        memcpy(r->buf + r->used, m->data, m->len);
        r->used = (uint16_t)(r->used + m->len);

        if (m->flags & NET_MSG_LAST) {
            /* 帧完成：校验长度范围 */
            uint16_t total = r->used;
            r->active = 0; r->used = 0;
            if (total < NET_FRAME_MIN) { r->st.drop_short++; return 0; }
            if (total > NET_FRAME_MAX) { r->st.drop_long++; return 0; }
            memcpy(out, r->buf, total);
            *out_len = total;
            r->st.frames_ok++;
            return 1;
        }
        return 0;

    default:
        r->st.drop_kind++;
        return NET_EPROTO;
    }
}

/* ---------- 内存队列（模拟 IPC 通道，深度 32） ---------- */

void net_queue_init(net_queue* q)
{
    if (!q) return;
    memset(q, 0, sizeof(*q));
}

int net_queue_push(net_queue* q, const net_msg* m)
{
    if (!q || !m) return NET_EINVAL;
    if (q->count >= NET_QUEUE_DEPTH) return NET_EAGAIN;
    q->q[q->tail] = *m;
    q->tail = (uint16_t)((q->tail + 1) % NET_QUEUE_DEPTH);
    q->count++;
    return NET_OK;
}

int net_queue_pop(net_queue* q, net_msg* m)
{
    if (!q || !m) return NET_EINVAL;
    if (q->count == 0) return NET_EAGAIN;
    *m = q->q[q->head];
    q->head = (uint16_t)((q->head + 1) % NET_QUEUE_DEPTH);
    q->count--;
    return NET_OK;
}

int net_frame_send(net_queue* q, const uint8_t* frame, uint16_t len,
                   net_yield_fn yield, void* ctx, unsigned yield_limit)
{
    if (!q || !frame || len < NET_FRAME_MIN || len > NET_FRAME_MAX)
        return NET_EINVAL;

    net_msg msgs[NET_FRAME_MAX_MSGS];
    int n = net_frame_split(frame, len, msgs, NET_FRAME_MAX_MSGS);
    if (n < 0) return n;

    unsigned yields = 0;
    int i = 0;
    while (i < n) {
        int r = net_queue_push(q, &msgs[i]);
        if (r == NET_OK) { i++; continue; }
        if (r != NET_EAGAIN) return r;
        if (!yield) return NET_EAGAIN;
        if (yields >= yield_limit) return NET_EAGAIN;
        if (yield(ctx)) return NET_EAGAIN;
        yields++;
    }
    return n;
}
