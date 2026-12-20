/* net/frame.h — 帧通道分片与重组
 *
 * 依据：《MimicryOS 网络设计与实现规范 v0.1》第 4.2 节、第 10 节。
 *   - 消息固定 48 字节，数据区 44 字节
 *   - kind: 1 起始片 / 2 后续片 / 3 控制请求 / 4 控制应答
 *   - flags bit0 = 本片是最后一帧片
 *   - 帧长（不含 FCS）必须在 60..1514；最大帧需 35 条消息
 *
 * 本模块是纯逻辑，不依赖内核、系统调用或 libc 之外的东西，
 * 既能在主机上编译测试，也能进入 Ring3 服务（只需 memcpy/memset）。
 */
#ifndef NET_FRAME_H
#define NET_FRAME_H

#include <stdint.h>

/* ---- 常量（规范 6 节） ---- */
#define NET_MSG_SIZE         48u
#define NET_MSG_DATA_MAX     44u
#define NET_QUEUE_DEPTH      32u
#define NET_FRAME_MIN        60u
#define NET_FRAME_MAX        1514u
#define NET_FRAME_MAX_MSGS   35u     /* ceil(1514/44) */

/* ---- 错误码 ---- */
#define NET_OK               0
#define NET_EINVAL          (-1)     /* 参数非法 */
#define NET_EAGAIN          (-2)     /* 队列满/空，调用方应让出 CPU 后重试 */
#define NET_EFULL           (-3)     /* 输出缓冲区不足 */
#define NET_EPROTO          (-4)     /* 非法 kind */

/* ---- msg.kind ---- */
#define NET_MSG_START        1u
#define NET_MSG_CONT         2u
#define NET_MSG_CTRL_REQ     3u
#define NET_MSG_CTRL_RESP    4u

/* ---- msg.flags ---- */
#define NET_MSG_LAST         0x01u

/* ---- 控制请求操作码（data[0]） ---- */
#define NET_CTRL_GETMAC      1u
#define NET_CTRL_LINK        2u
#define NET_CTRL_STATS       3u

/* 帧消息：固定 48 字节布局 */
typedef struct {
    uint8_t  kind;
    uint8_t  flags;
    uint16_t len;                    /* 1..44 */
    uint8_t  data[NET_MSG_DATA_MAX];
} net_msg;

/* 重组统计（规范 10 节要求"丢弃并计数"） */
typedef struct {
    uint32_t frames_ok;              /* 成功重组的完整帧 */
    uint32_t drop_short;             /* 帧长 < 60 */
    uint32_t drop_long;              /* 帧长 > 1514 */
    uint32_t drop_len;               /* len 字段为 0 或 > 44 */
    uint32_t drop_restart;           /* 拼接中收到新的起始片 */
    uint32_t drop_orphan;            /* 无起始片的后续片 */
    uint32_t drop_kind;              /* 非法 kind */
} net_rx_stats;

/* 重组器 */
typedef struct {
    uint8_t     buf[NET_FRAME_MAX];
    uint16_t    used;
    uint8_t     active;              /* 是否正在拼接一帧 */
    net_rx_stats st;
} net_reassembler;

void net_rx_init(net_reassembler* r);

/* 推入一条消息。
 * 返回 1 = out 中得到完整帧（*out_len 为帧长）；
 *       0 = 还没有完整帧（含被丢弃的情况）；
 *       负数 = 非法消息（NET_EINVAL / NET_EPROTO）。 */
int net_rx_push(net_reassembler* r, const net_msg* m,
                uint8_t* out, uint16_t* out_len);

/* 把一帧切成消息。out_cap 是 out 的容量（至少 NET_FRAME_MAX_MSGS）。
 * 返回消息条数，或负数错误码。 */
int net_frame_split(const uint8_t* frame, uint16_t len,
                    net_msg* out, uint16_t out_cap);

/* 固定深度队列：模拟 IPC 通道（规范 4.2 节队列深度 32）。 */
typedef struct {
    net_msg  q[NET_QUEUE_DEPTH];
    uint16_t head, tail, count;
} net_queue;

void net_queue_init(net_queue* q);
int  net_queue_push(net_queue* q, const net_msg* m);  /* NET_EAGAIN = 满 */
int  net_queue_pop(net_queue* q, net_msg* m);         /* NET_EAGAIN = 空 */

/* 让出 CPU 回调；返回非 0 表示放弃发送。 */
typedef int (*net_yield_fn)(void* ctx);

/* 经队列发送一帧：队列满时调用 yield(ctx) 后重试。
 * yield_limit 限制让出次数，防止无调度死循环（规范 7 节红线 1）。 */
int net_frame_send(net_queue* q, const uint8_t* frame, uint16_t len,
                   net_yield_fn yield, void* ctx, unsigned yield_limit);

#endif /* NET_FRAME_H */
