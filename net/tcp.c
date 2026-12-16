/* net/tcp.c — TCP 客户端状态机（规范 5.1 / 6 / 7 / 10 节） */
#include "tcp.h"
#include <string.h>
/* 本地以太网 MAC（由平台在发帧时填；此处仅构造 IP/TCP，以太网头留给回调层）
 * 为保持核心解耦，我们在 net_tcp_build 里只从 14 字节偏移写 IPv4+TCP。 */

void net_tcp_init(net_tcp_pcb* pcb,
                  const uint8_t* local_ip, const uint8_t* remote_ip,
                  uint16_t local_port, uint16_t remote_port,
                  uint32_t iss,
                  net_tcp_send_fn send_fn, void* send_ctx)
{
    if (!pcb) return;
    memset(pcb, 0, sizeof(*pcb));
    memcpy(pcb->local_ip, local_ip, 4);
    memcpy(pcb->remote_ip, remote_ip, 4);
    pcb->local_port = local_port;
    pcb->remote_port = remote_port;
    pcb->iss = iss;
    pcb->snd_nxt = iss;
    pcb->snd_una = iss;
    pcb->rcv_nxt = 0;
    pcb->snd_wnd = 1460;
    pcb->state = TCP_CLOSED;
    pcb->send_fn = send_fn;
    pcb->send_ctx = send_ctx;
}

int net_tcp_parse(const uint8_t* frame, uint16_t payload_off, uint16_t payload_len,
                  net_tcp_seg* seg)
{
    if (!frame || !seg || payload_len < 20) return TCP_EINVAL;
    const net_tcp* t = (const net_tcp*)(frame + payload_off);
    uint8_t off = (uint8_t)((t->off_flags >> 4) & 0x0Fu);
    uint16_t thlen = (uint16_t)off * 4u;
    if (thlen < 20 || thlen > payload_len) return TCP_EINVAL;

    seg->data_off = thlen;
    seg->flags = t->flags;
    seg->seq = ntohl(t->seq);
    seg->ack = ntohl(t->ack);
    seg->win = ntohs(t->win);
    seg->data = frame + payload_off + thlen;
    seg->data_len = (uint16_t)(payload_len - thlen);
    return TCP_OK;
}

uint16_t net_tcp_build(uint8_t* frame, const uint8_t* src_ip, const uint8_t* dst_ip,
                       uint16_t sport, uint16_t dport,
                       uint32_t seq, uint32_t ack, uint8_t flags,
                       const void* data, uint16_t data_len)
{
    uint16_t off = 14 + 20;                  /* TCP 头起点（以太网头 + IPv4 头） */
    net_tcp* t = (net_tcp*)(frame + off);
    t->sport = htons(sport);
    t->dport = htons(dport);
    t->seq = htonl(seq);
    t->ack = htonl(ack);
    t->off_flags = (uint8_t)(5 << 4);
    t->flags = flags;
    t->win = htons(8192);
    t->csum = 0;
    t->urg = 0;
    if (data && data_len) memcpy(frame + off + 20, data, data_len);

    uint16_t tcplen = (uint16_t)(20 + data_len);
    t->csum = htons(net_pseudo_csum(src_ip, dst_ip, NET_PROTO_TCP, tcplen, t));
    if (t->csum == 0) t->csum = htons(0xFFFFu);

    net_ipv4_build(frame, src_ip, dst_ip, NET_PROTO_TCP, tcplen);
    {
        /* 规范 4.2: 帧长必须 60..1514 (不含 FCS)。TCP SYN 等控制段
         * 只有 54 字节, 必须补 0 到以太网最小帧长 60, 否则帧通道拒绝。 */
        uint16_t total = (uint16_t)(14 + 20 + tcplen);
        if (total < 60) {
            memset(frame + total, 0, 60 - total);
            total = 60;
        }
        return total;
    }
}

/* 内部：构造并发送一个 TCP 段；frame 为临时栈缓冲。 */
static int tcp_emit(net_tcp_pcb* pcb, uint8_t flags,
                    const void* data, uint16_t len)
{
    uint8_t frame[NET_MAX_FRAME];
    memset(frame, 0, sizeof(frame));
    uint16_t total = net_tcp_build(frame, pcb->local_ip, pcb->remote_ip,
                                   pcb->local_port, pcb->remote_port,
                                   pcb->snd_nxt, pcb->rcv_nxt, flags,
                                   data, len);
    if (!pcb->send_fn) return TCP_EINVAL;
    return pcb->send_fn(pcb->send_ctx, frame, total);
}

int net_tcp_connect(net_tcp_pcb* pcb, uint32_t now)
{
    if (!pcb || pcb->state != TCP_CLOSED) return TCP_EINVAL;
    int r = tcp_emit(pcb, NET_TCP_SYN, 0, 0);
    if (r < 0) return r;
    pcb->state = TCP_SYN_SENT;
    pcb->snd_nxt = pcb->iss + 1;              /* SYN 占一个序号 */
    pcb->retrans_deadline = now + NET_TCP_RTO_TICKS;
    pcb->retrans_count = 0;
    return TCP_OK;
}

int net_tcp_input(net_tcp_pcb* pcb, const net_tcp_seg* seg)
{
    if (!pcb || !seg) return TCP_EINVAL;
    if (seg->flags & NET_TCP_RST) {
        pcb->state = TCP_ERROR;
        return TCP_ERST;
    }

    switch (pcb->state) {
    case TCP_SYN_SENT:
        /* 期待 SYN+ACK */
        if (!(seg->flags & NET_TCP_SYN) || !(seg->flags & NET_TCP_ACK))
            return TCP_OK;
        if (seg->ack != pcb->snd_nxt) return TCP_OK;   /* 非本连接的 ACK */
        pcb->rcv_nxt = seg->seq + 1;                   /* SYN 占一个序号 */
        pcb->snd_wnd = seg->win;
        pcb->snd_una = pcb->snd_nxt;
        /* 发 ACK 完成三次握手 */
        if (tcp_emit(pcb, NET_TCP_ACK, 0, 0) < 0) return TCP_EINVAL;
        pcb->state = TCP_ESTABLISHED;
        /* [fix] 握手完成后补发 SYN_SENT 期间缓冲的待发数据 */
        if (pcb->tx_valid && pcb->tx_len > 0) {
            if (tcp_emit(pcb, NET_TCP_PSH | NET_TCP_ACK, pcb->tx_buf, pcb->tx_len) < 0)
                return TCP_EINVAL;
            pcb->tx_sent = pcb->tx_len;
            pcb->snd_nxt += pcb->tx_len;
        }
        return TCP_OK;

    case TCP_ESTABLISHED:
        if (seg->flags & NET_TCP_FIN) {
            /* 对端主动关闭 → 回 ACK，进入 CLOSE_WAIT（简化：直接回 FIN） */
            pcb->rcv_nxt = seg->seq + 1;
            if (tcp_emit(pcb, NET_TCP_ACK, 0, 0) < 0) return TCP_EINVAL;
            pcb->state = TCP_CLOSE_WAIT;
            return net_tcp_close(pcb);
        }
        if (seg->flags & NET_TCP_ACK) {
            uint32_t acked = seg->ack - pcb->snd_una;
            if (seg->ack >= pcb->snd_una && acked <= pcb->tx_len) {
                pcb->snd_una = seg->ack;
                pcb->tx_valid = 0;
                pcb->tx_sent = 0;
            }
        }
        /* 收数据 */
        if (seg->data_len && pcb->rx_len + seg->data_len <= sizeof(pcb->rx_buf)) {
            memcpy(pcb->rx_buf + pcb->rx_len, seg->data, seg->data_len);
            pcb->rx_len = (uint16_t)(pcb->rx_len + seg->data_len);
            pcb->rcv_nxt += seg->data_len;
            if (tcp_emit(pcb, NET_TCP_ACK, 0, 0) < 0) return TCP_EINVAL;
        }
        return TCP_OK;

    case TCP_FIN_WAIT_1:
        if (seg->flags & NET_TCP_ACK) {
            pcb->state = TCP_FIN_WAIT_2;
            if (seg->flags & NET_TCP_FIN) {
                pcb->rcv_nxt = seg->seq + 1;
                tcp_emit(pcb, NET_TCP_ACK, 0, 0);
                pcb->state = TCP_TIME_WAIT;
            }
        }
        return TCP_OK;

    case TCP_FIN_WAIT_2:
        if (seg->flags & NET_TCP_FIN) {
            pcb->rcv_nxt = seg->seq + 1;
            tcp_emit(pcb, NET_TCP_ACK, 0, 0);
            pcb->state = TCP_TIME_WAIT;
        }
        return TCP_OK;

    case TCP_CLOSE_WAIT:
        return TCP_OK;

    default:
        return TCP_OK;
    }
}

int net_tcp_send(net_tcp_pcb* pcb, const void* data, uint16_t len)
{
    if (!pcb || len == 0 || len > sizeof(pcb->tx_buf)) return TCP_EINVAL;
    /* [fix] 连接建立前(SYN_SENT)收到的数据先缓冲, 握手完成后补发:
     * dl_main 在 CONNECT 返回后立即发 GET, 此时 SYN-ACK 未到,
     * 原逻辑直接返回 TCP_ECLOSED 丢弃, 导致 HTTP GET 永不发出。 */
    if (pcb->state == TCP_SYN_SENT) {
        /* [fix] 追加语义: 数据可经多次门铃分批到达, 不覆盖已缓冲内容 */
        if (len > (unsigned)(sizeof(pcb->tx_buf) - pcb->tx_len))
            return TCP_EINVAL;
        memcpy(pcb->tx_buf + pcb->tx_len, data, len);
        pcb->tx_len = (uint16_t)(pcb->tx_len + len);
        pcb->tx_valid = 1;
        return TCP_OK;
    }
    if (pcb->state != TCP_ESTABLISHED) return TCP_ECLOSED;
    memcpy(pcb->tx_buf, data, len);
    pcb->tx_len = len;
    pcb->tx_valid = 1;
    if (tcp_emit(pcb, NET_TCP_PSH | NET_TCP_ACK, data, len) < 0) return TCP_EINVAL;
    pcb->tx_sent = len;
    pcb->snd_nxt += len;
    /* 启动重传定时器（规范 6 节：起始 1 秒，每次翻倍）。
     * 用 snd_nxt 回滚基准：tick 重传时用 tx_buf 重发，序号用 snd_una+tx_len。 */
    pcb->retrans_deadline = 0;   /* 由平台在 send 时用当前 tick 填充 */
    return TCP_OK;
}

/* 设置发送后的重传基准时间（平台在 net_tcp_send 成功后调用）。 */
void net_tcp_arm_retrans(net_tcp_pcb* pcb, uint32_t now)
{
    if (pcb) {
        pcb->retrans_deadline = now + NET_TCP_RTO_TICKS;
        pcb->retrans_count = 0;
    }
}

int net_tcp_close(net_tcp_pcb* pcb)
{
    if (!pcb || pcb->state == TCP_CLOSED) return TCP_ECLOSED;
    if (tcp_emit(pcb, NET_TCP_FIN | NET_TCP_ACK, 0, 0) < 0) return TCP_EINVAL;
    pcb->snd_nxt++;
    pcb->state = TCP_FIN_WAIT_1;
    return TCP_OK;
}

int net_tcp_tick(net_tcp_pcb* pcb, uint32_t now)
{
    if (!pcb) return TCP_EINVAL;
    if (pcb->state == TCP_CLOSED || pcb->state == TCP_TIME_WAIT) return TCP_OK;
    /* ESTABLISHED 状态下若没有待确认的发送数据，也无需重传。 */
    if (pcb->state == TCP_ESTABLISHED && !pcb->tx_valid) return TCP_OK;
    if (now < pcb->retrans_deadline) return TCP_OK;

    if (pcb->retrans_count >= NET_TCP_MAX_RETRANS) {
        pcb->state = TCP_ERROR;
        return TCP_ETIMEOUT;
    }
    /* 重传最后一个未确认的段：SYN 或数据 */
    if (pcb->state == TCP_SYN_SENT) {
        pcb->snd_nxt = pcb->iss;
        tcp_emit(pcb, NET_TCP_SYN, 0, 0);
        pcb->snd_nxt = pcb->iss + 1;
    } else if (pcb->tx_valid && pcb->tx_len) {
        tcp_emit(pcb, NET_TCP_PSH | NET_TCP_ACK, pcb->tx_buf, pcb->tx_len);
    }
    pcb->retrans_count++;
    uint32_t rto = NET_TCP_RTO_TICKS << pcb->retrans_count;
    pcb->retrans_deadline = now + rto;
    return TCP_OK;
}
