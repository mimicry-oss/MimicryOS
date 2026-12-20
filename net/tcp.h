/* net/tcp.h — TCP 客户端状态机（规范 5.1：仅客户端，无监听）
 *
 * 依据规范 7 节：
 *   - 禁止无调度死循环：所有等待由 tick 驱动，有超时退出。
 *   - 初始序列号/本地端口不可预测（由 net_rand 回调提供）。
 *   - 所有长度字段先校验再使用。
 * 协议栈核心与硬件/系统调用解耦，只依赖四个平台函数
 *   （收帧、发帧、取时间、取随机数；见 net_stack.h）。
 */
#ifndef NET_TCP_H
#define NET_TCP_H

#include <stdint.h>
#include "eth.h"

/* TCP 头：20 字节（无选项） */
typedef struct __attribute__((packed)) {
    uint16_t sport;
    uint16_t dport;
    uint32_t seq;
    uint32_t ack;
    uint8_t  off_flags;     /* 高 4 位 = 数据偏移（4 字节单位），低 6 位标志 */
    uint8_t  flags;
    uint16_t win;
    uint16_t csum;
    uint16_t urg;
} net_tcp;

/* 标志位（在 low-byte flags 中） */
#define NET_TCP_FIN  0x01u
#define NET_TCP_SYN  0x02u
#define NET_TCP_RST  0x04u
#define NET_TCP_PSH  0x08u
#define NET_TCP_ACK  0x10u

/* 状态机（规范 5.1 客户端） */
typedef enum {
    TCP_CLOSED = 0,
    TCP_SYN_SENT,
    TCP_ESTABLISHED,
    TCP_FIN_WAIT_1,
    TCP_FIN_WAIT_2,
    TCP_CLOSING,
    TCP_TIME_WAIT,
    TCP_CLOSE_WAIT,
    TCP_LAST_ACK,
    TCP_ERROR
} net_tcp_state;

/* 错误码 */
#define TCP_OK              0
#define TCP_EINVAL         (-1)
#define TCP_ECLOSED        (-2)
#define TCP_ETIMEOUT       (-3)
#define TCP_EREFUSED       (-4)
#define TCP_ERST           (-5)
#define TCP_EBUSY          (-6)

/* 发帧回调：由平台层提供，把构造好的完整以太网帧发出去。
 * ctx 为平台私有上下文（主机测试里是帧捕获队列）。 */
typedef int (*net_tcp_send_fn)(void* ctx, const uint8_t* frame, uint16_t len);

/* TCP 控制块 */
typedef struct {
    net_tcp_send_fn send_fn;      /* 平台发帧回调 */
    void*           send_ctx;     /* 回调上下文 */
    uint8_t       local_ip[4];
    uint8_t       remote_ip[4];
    uint16_t      local_port;
    uint16_t      remote_port;
    uint32_t      snd_nxt;       /* 下一个发送序号 */
    uint32_t      snd_una;       /* 未确认的最小序号 */
    uint32_t      rcv_nxt;       /* 下一个期望接收序号 */
    uint16_t      snd_wnd;       /* 对端接收窗口 */
    uint32_t      iss;           /* 初始发送序号 */
    uint32_t      retrans_deadline; /* 重传到期 tick */
    uint8_t       retrans_count;
    net_tcp_state state;
    /* 接收缓冲（字节流） */
    uint8_t       rx_buf[512];
    uint16_t      rx_len;
    /* 发送缓冲（待重传数据，简化：单段，跨 MSS 分多次发） */
    uint8_t       tx_buf[512];
    uint16_t      tx_len;
    uint16_t      tx_sent;       /* 已发送但可能未确认的长度 */
    uint8_t       tx_valid;      /* tx_buf 中是否有待重传数据 */
} net_tcp_pcb;

/* TCP 分段（供核心处理） */
typedef struct {
    uint16_t data_off;      /* 数据偏移字节数 */
    uint8_t  flags;
    uint32_t seq;
    uint32_t ack;
    uint16_t win;
    const uint8_t* data;
    uint16_t data_len;
} net_tcp_seg;

/* 初始化控制块（iss/local_port 由调用方用随机源填好） */
void net_tcp_init(net_tcp_pcb* pcb,
                  const uint8_t* local_ip, const uint8_t* remote_ip,
                  uint16_t local_port, uint16_t remote_port,
                  uint32_t iss,
                  net_tcp_send_fn send_fn, void* send_ctx);

/* 发 SYN：启动三次握手。返回 0 成功。 */
int net_tcp_connect(net_tcp_pcb* pcb, uint32_t now);

/* 解析 TCP 段（frame 为完整以太网帧，payload_off/len 来自 IPv4 解析）。
 * 返回 0 成功并填充 seg；负数表示非法/截断。 */
int net_tcp_parse(const uint8_t* frame, uint16_t payload_off, uint16_t payload_len,
                  net_tcp_seg* seg);

/* 构造 TCP 段（写入 frame 的 14+20 偏移处），返回总段长（头+数据）。
 * 调用方负责先构造以太网头与 IPv4 头。 */
uint16_t net_tcp_build(uint8_t* frame, const uint8_t* src_ip, const uint8_t* dst_ip,
                       uint16_t sport, uint16_t dport,
                       uint32_t seq, uint32_t ack, uint8_t flags,
                       const void* data, uint16_t data_len);

/* 状态机：处理一个收到的 TCP 段（已由调用方确认是本机目标）。
 * 返回 0 成功；TCP_ERST/TCP_ECLOSED 等错误码。 */
int net_tcp_input(net_tcp_pcb* pcb, const net_tcp_seg* seg);

/* 状态机：把应用数据放入发送缓冲并尽可能发出（由回调发帧）。
 * data 长度不得超过 tx_buf 容量；分 MSS 发送由调用方循环调用。 */
int net_tcp_send(net_tcp_pcb* pcb, const void* data, uint16_t len);

/* 主动关闭（发 FIN）。 */
int net_tcp_close(net_tcp_pcb* pcb);

/* 设置发送后的重传基准时间（平台在 net_tcp_send 成功后调用）。 */
void net_tcp_arm_retrans(net_tcp_pcb* pcb, uint32_t now);

/* 重传/超时驱动：now 为当前 tick；若重传次数超上限（规范 6 节为 5 次），
 * 转入 TCP_ETIMEOUT。frame 缓冲由调用方提供。 */
#define NET_TCP_MAX_RETRANS  5u
#define NET_TCP_RTO_TICKS    100u   /* 起始 1 秒（PIT 100Hz），每次翻倍 */
int net_tcp_tick(net_tcp_pcb* pcb, uint32_t now);

#endif /* NET_TCP_H */
