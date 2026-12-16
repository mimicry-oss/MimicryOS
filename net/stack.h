/* net/stack.h — 协议栈服务核心（规范第 8 节）
 *
 * 协议栈核心与硬件/系统调用解耦，只依赖四个平台函数：
 *   收帧、发帧、取时间、取随机数。
 * 主机侧用回环/内存队列模拟；M1 时换成 IPC 帧通道与 PIT/RDTSC。
 */
#ifndef NET_STACK_H
#define NET_STACK_H

#include <stdint.h>
#include "eth.h"
#include "tcp.h"
#include "dns.h"
#include "frame.h"

#define NET_ARP_CACHE    16u

/* 平台接口（规范第 8 节） */
typedef struct {
    /* 收一帧：成功返回帧长，无帧返回 0，错误返回负数 */
    int  (*recv_frame)(void* ctx, uint8_t* buf, uint16_t cap);
    /* 发一帧：返回 0 成功 */
    int  (*send_frame)(void* ctx, const uint8_t* frame, uint16_t len);
    /* 当前 tick */
    uint32_t (*now)(void* ctx);
    /* 随机数：返回 32 位不可预测值（ISN、端口、DNS txid） */
    uint32_t (*rand)(void* ctx);
    void* ctx;
} net_platform;

/* HTTP 下载结果 */
typedef struct {
    uint8_t  status_code;       /* HTTP 状态码（如 200） */
    uint16_t body_len;          /* 响应体长度 */
    /* 响应体由调用方提供的缓冲承载（stack 内不动态分配） */
} net_http_result;

typedef struct net_stack {
    net_platform plat;
    uint8_t  mac[6];
    uint8_t  ip[4];
    uint8_t  gateway[4];
    uint8_t  dns_server[4];
    /* TCP 发包时的目标 MAC（由 ARP 解析结果填入；未解析则用广播） */
    uint8_t  gw_mac[6];
    uint8_t  gateway_mac_valid;
    /* ARP 缓存 */
    struct {
        uint8_t ip[4];
        uint8_t mac[6];
        uint32_t expiry;
        uint8_t  used;
    } arp[NET_ARP_CACHE];
    /* 帧通道（收方向重组器） */
    net_reassembler rx;
    /* TCP 控制块（v1 单连接，规范 6 节并发上限可后续扩展） */
    net_tcp_pcb tcp;
    /* TCP 发送回调上下文: 放结构体内, 避免静态存储 (规范 §8 不依赖 .bss) */
    struct { struct net_stack* s; } tcp_ctx;
    /* [fix] TCP 输入路由回调: 多 socket 时按 dport 分发到对应 pcb
     * (netstack_main 提供); 未设置走 v1 单连接 (s->tcp) */
    int (*tcp_route_fn)(void* ctx, const uint8_t* frame, uint16_t off,
                        uint16_t plen, void* seg, uint16_t dport);
    void* tcp_route_ctx;
    /* [debug] 帧类型钩子 */
    void (*dbg_hook)(void* ctx, char kind);
    void* dbg_ctx;
    /* 待处理的 DNS 查询（HTTP 用） */
    net_dns  dns_q;
    uint8_t  dns_ip[4];
    uint8_t  dns_done;
} net_stack;

/* 初始化：配置静态地址（规范 5.1 v1 静态 IPv4）。 */
int net_stack_init(net_stack* s, const net_platform* plat,
                   const uint8_t mac[6], const uint8_t ip[4],
                   const uint8_t gateway[4], const uint8_t dns[4]);

/* 查 ARP 缓存；命中返回 0 并填 mac，未命中返回 -1。 */
int net_arp_lookup(net_stack* s, const uint8_t ip[4], uint8_t mac[6]);

/* 发一帧以太网帧（填以太网头后交平台 send_frame）。 */
int net_stack_send_eth(net_stack* s, const uint8_t* payload, uint16_t len,
                       uint16_t ethertype, const uint8_t dst_mac[6]);

/* 驱动一次：收帧、解复用、处理 TCP；应用应周期性调用（无调度死循环）。
 * 返回处理的帧数。 */
int net_stack_poll(net_stack* s);

/* 发 ICMP echo 请求到指定 IP。 */
int net_stack_ping(net_stack* s, const uint8_t ip[4], uint16_t payload_len);

/* A 记录解析（发 UDP 查询）。
 * 主机名存入内部 dns 状态；结果放 s->dns_ip，dns_done=1。 */
int net_stack_resolve(net_stack* s, const char* name);

/* HTTP GET：解析域名 → TCP 连接 → 发 GET → 收响应。
 * 这是同步阻塞式封装，靠 poll 推进并带超时（规范 7 节禁止死循环）。
 * host 如 "example.com"，path 如 "/index.html"，响应体写入 out（cap 容量）。
 * 返回 0 成功并填 result；失败返回负数。 */
int net_stack_http_get(net_stack* s, const char* host, const char* path,
                       uint8_t* out, uint16_t cap, net_http_result* result);

#endif /* NET_STACK_H */
