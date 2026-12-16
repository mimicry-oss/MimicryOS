/* net/netstack_main.c — 协议栈服务进程 (Ring3)
 *
 * 网络规范 §2/§4/§8：
 *   - 协议栈服务是独立的 Ring3 进程，只通过帧通道与网卡驱动服务通信
 *   - 核心 (eth/arp/ipv4/icmp/tcp/dns/http) 与硬件和系统调用解耦，
 *     对外只依赖"收帧、发帧、取时间、取随机数"四个函数 (规范 §8)
 *   - 本文件就是这四个函数在目标机上的实现:
 *       recv_frame  ← 帧通道 (协议栈→驱动 之外的接收方向: 驱动→协议栈)
 *       send_frame  ← 帧通道 (协议栈→驱动)
 *       now         ← PIT tick
 *       rand        ← RDTSC + 计数器混合 (规范 N8)
 *
 * 产物形态：平坦二进制，位置无关，入口结束调 SYS_EXIT(60)，不依赖 .bss，
 * 缓冲区来自 SYS_BRK (与 MFS 规范 5.2/5.3 相同的装载约定)。
 */
#include "stack.h"
#include "frame.h"

#include <stdint.h>

/* ---- 系统调用号 (见 usermode.asm / rust_kernel.rs) ---- */
#define SYS_WRITE      1
#define SYS_IPC_SEND   4
#define SYS_IPC_RECV_NB 29
#define SYS_YIELD     12
#define SYS_SLEEP     14
#define SYS_BRK       15
#define SYS_CAP_GET   27
#define SYS_EP_CREATE 28
#define SYS_VMO_CREATE 9
#define SYS_EXIT      60

/* fd15 -> 屏幕第 32 行 (专用行, 不与网卡驱动 fd5/行22、快照客户端 fd13/行30 抢) */
#define NS_LOG_FD     15

/* ---- [debug] 事件轨迹: 0x2102940 起顺序记录, 监控 xp 可读 ---- */
static volatile unsigned char * const NS_TRACE = (volatile unsigned char *)0x2102940;
static unsigned int ns_trace_n = 1;   /* 非 0: 避开 .bss (平坦二进制丢弃) */
static void ns_trace(unsigned char ev) {
    NS_TRACE[ns_trace_n & 0xFF] = ev;
    ns_trace_n++;
}

/* ---- 令牌页 (内核写) ---- */
#define MFSCLI_TOKEN  0x003FF00CUL   /* 复用: 协议栈取帧通道端点用 role 5 更好, 见下 */

/* 帧通道端点由 SYS_CAP_GET(role=5) 取得: 协议栈→驱动方向 */
#define CAP_ROLE_TX     6u
/* 帧通道端点 role=2: 驱动→协议栈方向 */
#define CAP_ROLE_RX     7u

#define FRAME_BUF_MAX  (NET_FRAME_MAX + 16u)
#define RECV_MSG_MAX   64u

/* ---- 极简运行时 (目标机无 CRT; MFS 规范 5.1 同款约束) ---- */
void *memcpy(void *d, const void *s, unsigned int n)
{
    unsigned char *dp = (unsigned char *)d;
    const unsigned char *sp = (const unsigned char *)s;
    unsigned int i = 0;
    while (i < n) { dp[i] = sp[i]; i++; }
    return d;
}

void *memset(void *d, int c, unsigned int n)
{
    unsigned char *dp = (unsigned char *)d;
    unsigned int i = 0;
    while (i < n) { dp[i] = (unsigned char)c; i++; }
    return d;
}

int memcmp(const void *a, const void *b, unsigned int n)
{
    const unsigned char *x = (const unsigned char *)a;
    const unsigned char *y = (const unsigned char *)b;
    unsigned int i = 0;
    while (i < n) {
        if (x[i] != y[i]) return (int)x[i] - (int)y[i];
        i++;
    }
    return 0;
}

unsigned int strlen(const char *s)
{
    unsigned int n = 0;
    while (s[n]) n++;
    return n;
}

/* snprintf 的最小实现: 本文件只用到一种格式 ("GET %s ... Host: %s ..."),
 * 这里只支持 %s 与 %% 两种, 其余按原样输出。 */
int snprintf(char *dst, unsigned int cap, const char *fmt, ...)
{
    /* 可变参数用 va_list 取; 目标机无 CRT, 自行用寄存器取参 */
    const char *a1 = 0;
    const char *a2 = 0;
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    a1 = __builtin_va_arg(ap, const char *);
    a2 = __builtin_va_arg(ap, const char *);
    __builtin_va_end(ap);

    {
        unsigned int o = 0;
        unsigned int ai = 0;
        const char *args[2];
        args[0] = a1;
        args[1] = a2;
        while (*fmt && o + 1 < cap) {
            if (fmt[0] == '%' && fmt[1] == 's') {
                const char *s2 = args[ai < 2 ? ai : 1];
                ai++;
                if (s2) {
                    while (*s2 && o + 1 < cap) { dst[o++] = *s2++; }
                }
                fmt += 2;
                continue;
            }
            if (fmt[0] == '%' && fmt[1] == '%') {
                if (o + 1 < cap) dst[o++] = '%';
                fmt += 2;
                continue;
            }
            dst[o++] = *fmt++;
        }
        dst[o] = 0;
        return (int)o;
    }
}

/* fortify 版: 边界由调用方保证, 直接转调普通版本 */
void *__memcpy_chk(void *d, const void *s, unsigned int n, unsigned int dlen)
{
    (void)dlen;
    return memcpy(d, s, n);
}

void *__memset_chk(void *d, int c, unsigned int n, unsigned int dlen)
{
    (void)dlen;
    return memset(d, c, n);
}

void *__memmove_chk(void *d, const void *s, unsigned int n, unsigned int dlen)
{
    unsigned char *dp = (unsigned char *)d;
    const unsigned char *sp = (const unsigned char *)s;
    unsigned int i = 0;
    (void)dlen;
    if (dp == sp || n == 0) return d;
    if (dp < sp) { while (i < n) { dp[i] = sp[i]; i++; } }
    else { i = n; while (i > 0) { i--; dp[i] = sp[i]; } }
    return d;
}

/* ---- 系统调用桩 (GCC/ELF 版) ---- */
static inline long long sys_call(long long nr, long long a1, long long a2,
                                 long long a3, long long a4)
{
    long long ret;
    register long long r10 __asm__("r10") = a4;
    __asm__ volatile (
        "int $0x80"
        : "=a"(ret)
        : "a"(nr), "D"(a1), "S"(a2), "d"(a3), "r"(r10)
        : "%rcx", "%r11", "memory");
    return ret;
}

#ifndef NULL
#define NULL ((void*)0)
#endif

/* ---- 全局状态 (不依赖 .bss: 全部由 SYS_BRK 申请) ---- */
/* ---- socket 服务 (规范 §5.2/§5.3) ---- */
#define NS_SOCK_MAX 4
#define NS_MSG_OP   0
#define NS_MSG_TAG  4
#define NS_MSG_ARG0 8
#define NS_MSG_ARG1 12
#define NS_MSG_IPV4 16
#define NS_MSG_PORT 20
#define NS_MSG_FLAGS 22
#define NS_OP_SOCKET  1
#define NS_OP_CONNECT 2
#define NS_OP_CLOSE   4
#define NS_OP_STATUS  5
#define NS_OP_DATA    6    /* 数据面: 应用→栈 发送数据 (旧 IPC 路径, 保留兼容) */
#define NS_OP_TXAVAIL 7    /* 规范 §5.4 通知: app→栈, TX 环由空变非空 */
#define NS_OP_RXAVAIL 8    /* 规范 §5.4 通知: 栈→app, RX 环由空变非空 */

/* 规范 §5.4/§6: 每套接字一个共享内存对象 (vmo.asm 固定 16 KiB),
 * 头 64 字节, 其余平分给发送环 (app→栈) 与接收环 (栈→app)。 */
#define NS_VMO_SIZE   16384
#define NS_RING_HDR   64
#define NS_RING_HALF  ((NS_VMO_SIZE - NS_RING_HDR) / 2)   /* 8160 */
#define NS_RING_TX_OFF NS_RING_HDR                        /* 发送环数据区 */
#define NS_RING_RX_OFF (NS_RING_HDR + NS_RING_HALF)       /* 接收环数据区 */
/* 环头布局: 0=magic 4=snd_wpos 8=snd_rpos 12=rcv_wpos 16=rcv_rpos 20=ringsz */
#define NS_RING_MAGIC 0
#define NS_RING_SND_W 4
#define NS_RING_SND_R 8
#define NS_RING_RCV_W 12
#define NS_RING_RCV_R 16
#define NS_RING_RINGSZ 20
#define NS_RING_MAGIC_V 0x3152534Eu   /* 'NSR1' 小端 */

struct ns_socket {
    net_tcp_pcb  pcb;
    unsigned int ep;        /* 应用持有的套接字端点 */
    unsigned int vmo;       /* VMO 槽号 (getaddr 的 deref 句柄, 规范 N6) */
    unsigned long long vmo_base; /* VMO 恒等基址 (vmo.asm 返回 64 位) */
    int          used;
};

struct netstack_ctx {
    net_stack      stack;          /* 协议栈核心 */
    unsigned char  frame_buf[FRAME_BUF_MAX];  /* 收帧缓冲 */
    unsigned char  tx_buf[FRAME_BUF_MAX];      /* 发帧缓冲 */
    unsigned char  msg[RECV_MSG_MAX];          /* 收消息缓冲 */
    net_msg        out_msgs[NET_FRAME_MAX_MSGS]; /* 发送分片 */
    unsigned int   tx_ep;          /* 协议栈→驱动 端点 */
    unsigned int   rx_ep;          /* 驱动→协议栈 端点 */
    unsigned int   main_ep;        /* 应用→协议栈 主端点 (SOCKET 请求) */
    int            skip_recv;     /* 应答回发后跳过下一轮收 (防自激) */
    struct ns_socket socks[NS_SOCK_MAX]; /* 已创建的套接字 */
    unsigned int   rx_len;         /* 重组中的帧长 */
    unsigned int   rx_seen_start;  /* 重组状态 */
    unsigned long long tick;       /* 时间源 */
    unsigned int   rnd;           /* 随机源状态 */
    unsigned int   next_port;     /* [fix] 临时端口计数器: socket 槽位复用后
                                   * 40100+i 会撞上 slirp 里未消亡的旧连接
                                   * (新 SYN 被回裸 ACK, 永无 SYN-ACK) */
};

/* ---- 规范 §5.4 环形缓冲操作 ----
 * 位置是自由递增的 u32 计数; used = wpos - rpos (u32 回绕安全)。
 * 生产者只写 wpos, 消费者只写 rpos; 单生产者单消费者。
 * 规范 §5.4: 越界、回退或超出环大小的位置一律视为应用出错。 */

/* 位置合法性: 不回退且积压不超环容量 */
static int ns_ring_sane(unsigned w, unsigned r) {
    if (w < r) return 0;                 /* 回退 */
    if (w - r > (unsigned)NS_RING_HALF) return 0;  /* 超出环大小 */
    return 1;
}

/* 读环头 u32 */
static unsigned ns_ring_rd32(unsigned char *base, unsigned off) {
    return (unsigned)base[off] | ((unsigned)base[off + 1] << 8)
         | ((unsigned)base[off + 2] << 16) | ((unsigned)base[off + 3] << 24);
}

/* 写环头 u32 */
static void ns_ring_wr32(unsigned char *base, unsigned off, unsigned v) {
    base[off] = (unsigned char)(v & 0xFF);
    base[off + 1] = (unsigned char)((v >> 8) & 0xFF);
    base[off + 2] = (unsigned char)((v >> 16) & 0xFF);
    base[off + 3] = (unsigned char)((v >> 24) & 0xFF);
}

/* 向环写 n 字节 (调用方先验 used + n <= HALF); 支持环绕两段拷贝 */
static void ns_ring_put(unsigned char *base, unsigned data_off,
                        unsigned wpos, const unsigned char *src, unsigned n) {
    unsigned idx = wpos % (unsigned)NS_RING_HALF;
    unsigned tail = (unsigned)NS_RING_HALF - idx;
    if (n <= tail) {
        memcpy(base + data_off + idx, src, n);
    } else {
        memcpy(base + data_off + idx, src, tail);
        memcpy(base + data_off, src + tail, n - tail);
    }
}

/* 从环读 n 字节 (调用方先验 used >= n); 支持环绕两段拷贝 */
static void ns_ring_get(unsigned char *base, unsigned data_off,
                        unsigned rpos, unsigned char *dst, unsigned n) {
    unsigned idx = rpos % (unsigned)NS_RING_HALF;
    unsigned tail = (unsigned)NS_RING_HALF - idx;
    if (n <= tail) {
        memcpy(dst, base + data_off + idx, n);
    } else {
        memcpy(dst, base + data_off + idx, tail);
        memcpy(dst + tail, base + data_off, n - tail);
    }
}

/* ---- 平台接口实现 ---- */

/* 收一帧: 从"驱动→协议栈"通道收分片并重组。
 * 返回帧长, 无帧返回 0, 出错返回负数。 */
static int plat_recv_frame(void *ctx, uint8_t *buf, uint16_t cap)
{
    struct netstack_ctx *c = (struct netstack_ctx *)ctx;
    long long r;
    unsigned long long len_out = 0;
    unsigned int cap_out = 0;

    for (;;) {
        /* 内核约定: rdi=端点 rsi=缓冲 rdx=长度输出指针 r8=能力输出指针。
         * sys_call 桩把第 5 参放 r10, 第 4 参放 rdx; 这里长度输出占第 3 参,
         * 能力输出走第 5 参会落到 r10 —— 内核从 r8 读, 故直接内联 asm 设 r8。 */
        {
            register long long cap_ptr __asm__("r8") =
                (long long)(unsigned long long)&cap_out;
            __asm__ volatile (
                "int $0x80"
                : "=a"(r)
                : "a"((long long)SYS_IPC_RECV_NB), "D"((long long)c->rx_ep),
                  "S"((long long)(unsigned long long)c->msg),
                  "d"((long long)(unsigned long long)&len_out),
                  "r"(cap_ptr)
                : "%rcx", "%r11", "memory");
        }
        if (r == -1) return 0;              /* 通道空 */
        break;
    }

    {
        unsigned char kind = c->msg[0];
        unsigned char flags = c->msg[1];
        unsigned int len = (unsigned int)c->msg[2] | ((unsigned int)c->msg[3] << 8);
        if (kind == NET_MSG_CTRL_REQ || kind == NET_MSG_CTRL_RESP) return 0;
        if (len == 0 || len > NET_MSG_DATA_MAX) return 0;

        if (kind == NET_MSG_START) {
            /* 新起始片: 丢弃之前未完成的拼接 (规范 4.2) */
            c->rx_len = 0;
            c->rx_seen_start = 1;
        } else if (kind != NET_MSG_CONT) {
            return 0;
        }

        if (c->rx_len + len > NET_FRAME_MAX) { c->rx_len = 0; return 0; }
        if (cap < c->rx_len + len) { c->rx_len = 0; return 0; }
        memcpy(buf + c->rx_len, c->msg + 4, len);
        c->rx_len += len;

        if (!(flags & NET_MSG_LAST)) return 0;   /* 还没收完 */

        {
            unsigned int total = c->rx_len;
            c->rx_len = 0;
            if (total < NET_FRAME_MIN || total > NET_FRAME_MAX) return 0;
            return (int)total;
        }
    }
}

/* 发一帧: 按规范 4.2 分片后经"协议栈→驱动"通道发出。
 * 队列满时让出 CPU 后重试, 不得丢片 (规范 4.2 + N10)。 */
static int plat_send_frame(void *ctx, const uint8_t *frame, uint16_t len)
{
    struct netstack_ctx *c = (struct netstack_ctx *)ctx;
    int n;
    int i;


    n = net_frame_split(frame, len, c->out_msgs, NET_FRAME_MAX_MSGS);
    if (n < 0) return n;

    for (i = 0; i < n; i++) {
        for (;;) {
            long long r = sys_call(SYS_IPC_SEND, (long long)c->tx_ep,
                                   (long long)(unsigned long long)&c->out_msgs[i],
                                   (long long)NET_MSG_SIZE, 0);
            if (r == 0) {
                break;                 /* 发出去了 */
            }
            /* 队列满: 让出 CPU 后重试, 不得丢片 */
            sys_call(SYS_YIELD, 0, 0, 0, 0);
        }
    }
    return 0;
}

/* [fix] TCP socket 发帧回调: tcp_emit 构造的帧以太网头为空,
 * 这里补 MAC/广播 + ethertype, 再交给 plat_send_frame 拆片发送。
 * 与 stack.c 的 stack_tcp_send 同逻辑, 但作用于 socket PCB 的 send_fn。 */
static int tcp_sock_send(void *send_ctx, const uint8_t *frame, uint16_t len)
{
    struct netstack_ctx *c = (struct netstack_ctx *)send_ctx;
    uint8_t f[NET_MAX_FRAME];
    if (len > sizeof(f)) return -1;
    memcpy(f, frame, len);
    if (len >= 14) {
        memcpy(f + 6, c->stack.mac, 6);            /* src MAC */
        if (c->stack.gateway_mac_valid)
            memcpy(f, c->stack.gw_mac, 6);         /* dst = gateway */
        else
            memset(f, 0xFF, 6);                    /* dst = broadcast */
        f[12] = 0x08; f[13] = 0x00;                /* ethertype IPv4 */
    }
    return plat_send_frame(c, f, len);
}


/* 取时间: PIT tick 计数 */
static uint32_t plat_now(void *ctx)
{
    struct netstack_ctx *c = (struct netstack_ctx *)ctx;
    c->tick += 1;
    return (uint32_t)(c->tick & 0xFFFFFFFFu);
}

/* 随机源: RDTSC + 计数器混合 (规范 N8: 不可预测, 不得固定值或简单递增) */
static uint32_t plat_rand(void *ctx)
{
    struct netstack_ctx *c = (struct netstack_ctx *)ctx;
    uint32_t lo, hi;
    uint32_t mix;

    __asm__ volatile ("rdtsc" : "=a"(lo), "=d"(hi));
    c->rnd = c->rnd * 1664525u + 1013904223u;   /* LCG 扩散 */
    mix = lo ^ hi;
    mix ^= c->rnd;
    mix = (mix << 13) | (mix >> 19);             /* xorshift 混合 */
    mix ^= (uint32_t)(c->tick * 2654435761u);
    if (mix == 0) mix = 0x9E3779B9u;             /* 不得返回 0 */
    return mix;
}

/* ---- 配置 (规范 5.1: v1 静态 IPv4) ---- */
static const uint8_t CFG_MAC[6]      = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };
static const uint8_t CFG_IP[4]       = { 10, 0, 2, 15 };
static const uint8_t CFG_GATEWAY[4]  = { 10, 0, 2, 2 };
static const uint8_t CFG_DNS[4]      = { 10, 0, 2, 3 };

/* ---- 服务入口 ---- */
/* [debug] 帧类型打印 */
static void frame_dbg(void* ctx, char kind) {
    (void)ctx;
    char dbg[3];
    dbg[0] = kind;
    dbg[1] = '\n';
    sys_call(SYS_WRITE, 20, (long long)(unsigned long long)dbg, 2, 0);
}

/* [fix] TCP 输入按 dport 路由到 socket 表 (规范 §5.2: 应用持有
 * 哪个套接字端点才能操作哪个套接字 — 多 socket 必须分发) */
static int tcp_input_route(void* ctx, const uint8_t* frame, uint16_t off,
                           uint16_t plen, void* segp, uint16_t dport) {
    struct netstack_ctx* c = (struct netstack_ctx*)ctx;
    net_tcp_seg* seg = (net_tcp_seg*)segp;
    int i;
    /* [debug] TCP 段到达: 'T' + flags 低 nibble */
    {
        char dbg[4];
        dbg[0] = 'T';
        dbg[1] = (char)('0' + (seg->flags & 0xF));
        dbg[2] = '\n';
        sys_call(SYS_WRITE, 20, (long long)(unsigned long long)dbg, 3, 0);
    }
    for (i = 0; i < NS_SOCK_MAX; i++) {
        if (c->socks[i].used && c->socks[i].pcb.local_port == dport) {
            net_tcp_input(&c->socks[i].pcb, seg);
            return 1;
        }
    }
    return 0;
}

void netstack_main(void)
{
    struct netstack_ctx *c;
    net_platform plat;
    unsigned char *heap;

    /* 全部状态从 SYS_BRK 申请 (规范: 不依赖 .bss) */
    heap = (unsigned char *)sys_call(SYS_BRK, (long long)sizeof(struct netstack_ctx), 0, 0, 0);
    if ((long long)(unsigned long long)heap == -1) {
        sys_call(SYS_WRITE, NS_LOG_FD, (long long)(unsigned long long)"NS NO HEAP\n", 11, 0);
        goto out;
    }
    c = (struct netstack_ctx *)heap;
    memset(c, 0, sizeof(*c));

    /* 帧通道端点: role 5 = 协议栈→驱动, role 2 = 驱动→协议栈 */
    c->tx_ep = (unsigned int)sys_call(SYS_CAP_GET, (long long)CAP_ROLE_TX, 0, 0, 0);
    c->rx_ep = (unsigned int)sys_call(SYS_CAP_GET, (long long)CAP_ROLE_RX, 0, 0, 0);
    if (c->tx_ep == 0 || c->tx_ep == (unsigned int)-1 ||
        c->rx_ep == 0 || c->rx_ep == (unsigned int)-1) {
        sys_call(SYS_WRITE, NS_LOG_FD, (long long)(unsigned long long)"NS NO EP\n", 9, 0);
        goto out;
    }

    memset(&plat, 0, sizeof(plat));
    plat.recv_frame = plat_recv_frame;
    plat.send_frame = plat_send_frame;
    plat.now = plat_now;
    plat.rand = plat_rand;
    plat.ctx = c;

    if (net_stack_init(&c->stack, &plat, CFG_MAC, CFG_IP, CFG_GATEWAY, CFG_DNS) != 0) {
        sys_call(SYS_WRITE, NS_LOG_FD, (long long)(unsigned long long)"NS INIT FAIL\n", 13, 0);
        goto out;
    }

    /* [fix] 注册 TCP 输入路由回调 (socket 表按 dport 分发) */
    c->stack.tcp_route_fn = tcp_input_route;
    c->stack.tcp_route_ctx = c;
    c->stack.dbg_hook = frame_dbg;
    c->stack.dbg_ctx = c;

    sys_call(SYS_WRITE, NS_LOG_FD, (long long)(unsigned long long)"NETSTACK READY\n", 14, 0);

    /* 主端点: 应用→协议栈 的 SOCKET 请求 (规范 §5.2/§5.3)
     * 内核把主端点拆成两条通道 + 网关 (同 MFS):
     *   role 11 = 客户端通道 (dl_main 发请求, 网关路由到服务端)
     *   role 14 = 服务端通道 (netstack 收请求, 回发应答经网关路由回客户端)
     * netstack 持服务端通道, 收到的请求发回应答也经服务端通道 (网关自动路由回发起方)。 */
    {
        long long r = sys_call(SYS_CAP_GET, (long long)14, 0, 0, 0);
        if (r <= 0 || r == (long long)-1) {
            sys_call(SYS_WRITE, NS_LOG_FD, (long long)(unsigned long long)"NS NO MAIN EP\n", 15, 0);
            goto out;
        }
        c->main_ep = (unsigned int)(unsigned long long)r;
    }

    /* 主循环: socket 服务 + 协议栈轮询 (规范 §7.1: 循环必须让出 CPU) */
    unsigned hb = 0;
    for (;;) {
        hb++;  /* 轮次计数 (心跳探针已移除) */
        /* socket 服务: 非阻塞收主端点的请求 */
        {
            unsigned long long len_out = 0;
            if (c->skip_recv) {
                c->skip_recv = 0;
                sys_call(SYS_YIELD, 0, 0, 0, 0);
            } else {
            unsigned int cap_out = 0;
            long long r;
            {
                register long long cap_ptr __asm__("r8") =
                    (long long)(unsigned long long)&cap_out;
                __asm__ volatile (
                    "int $0x80"
                    : "=a"(r)
                    : "a"((long long)SYS_IPC_RECV_NB), "D"((long long)c->main_ep),
                      "S"((long long)(unsigned long long)c->msg),
                      "d"((long long)(unsigned long long)&len_out),
                      "r"(cap_ptr)
                    : "%rcx", "%r11", "memory");
            }
            if (r == 0 && len_out >= 4) {
                unsigned int op = (unsigned int)c->msg[0]
                    | ((unsigned int)c->msg[1] << 8)
                    | ((unsigned int)c->msg[2] << 16)
                    | ((unsigned int)c->msg[3] << 24);
                /* 事件轨迹: 'S'(SOCKET 请求) 'C'(CONNECT 请求) */
                if (op == 1) ns_trace('S');
                else if (op == 2) ns_trace('C');
                unsigned int tag = (unsigned int)c->msg[4]
                    | ((unsigned int)c->msg[5] << 8)
                    | ((unsigned int)c->msg[6] << 16)
                    | ((unsigned int)c->msg[7] << 24);
                unsigned int flags = (unsigned int)c->msg[22]
                    | ((unsigned int)c->msg[23] << 8);
                unsigned int arg0 = (unsigned int)c->msg[8]
                    | ((unsigned int)c->msg[9] << 8)
                    | ((unsigned int)c->msg[10] << 16)
                    | ((unsigned int)c->msg[11] << 24);
                unsigned int arg1 = (unsigned int)c->msg[12]
                    | ((unsigned int)c->msg[13] << 8)
                    | ((unsigned int)c->msg[14] << 16)
                    | ((unsigned int)c->msg[15] << 24);
                unsigned int ipv4 = (unsigned int)c->msg[16]
                    | ((unsigned int)c->msg[17] << 8)
                    | ((unsigned int)c->msg[18] << 16)
                    | ((unsigned int)c->msg[19] << 24);
                unsigned int port = (unsigned int)c->msg[20]
                    | ((unsigned int)c->msg[21] << 8);

                /* 应答 (规范 §5.3: 48B, op@0 status@4 tag@8 value@12) */
                unsigned char resp[48];
                memset(resp, 0, 48);
                resp[0] = (unsigned char)(op & 0xFF);
                resp[1] = (unsigned char)((op >> 8) & 0xFF);
                resp[2] = (unsigned char)((op >> 16) & 0xFF);
                resp[3] = (unsigned char)((op >> 24) & 0xFF);
                resp[4] = 0; resp[5] = 0; resp[6] = 0; resp[7] = 0; /* status = 0 */
                resp[8] = (unsigned char)(tag & 0xFF);
                resp[9] = (unsigned char)((tag >> 8) & 0xFF);
                resp[10] = (unsigned char)((tag >> 16) & 0xFF);
                resp[11] = (unsigned char)((tag >> 24) & 0xFF);

                unsigned int status = 0;
                unsigned int value = 0;
                unsigned int resp_cap = 0;  /* 应答随行的能力 (规范 N6): SOCKET 回套接字端点 */

                if (op == NS_OP_SOCKET) {
                    sys_call(SYS_WRITE, 21, (long long)(unsigned long long)"SSS\n", 4, 0);
                    /* 创建套接字 (规范 §5.3): flags 位0 = TCP */
                    int i;
                    for (i = 0; i < NS_SOCK_MAX; i++) {
                        if (!c->socks[i].used) {
                            {
                                /* net_tcp_init 无条件拷贝 local_ip/remote_ip 各 4 字节,
                                 * 不能传 NULL (会触发 CR2=0 页错误)。用配置 IP
                                 * 与零地址初始化, CONNECT 时再填真实对端。 */
                                unsigned char zero_ip[4] = {0, 0, 0, 0};
                                /* [fix] 用 tcp_sock_send 而非裸 plat_send_frame:
                                 * 后者不填以太网头, 导致发出去的 SYN MAC 全零。 */
                                net_tcp_init(&c->socks[i].pcb, CFG_IP, zero_ip,
                                            0, 0, plat_rand(c), tcp_sock_send, c);
                            }
                            {
                                long long er = sys_call(SYS_EP_CREATE, 0, 0, 0, 0);
                                sys_call(SYS_WRITE, 20, (long long)(unsigned long long)(er > 0 ? "SA" : "SB"), 2, 0);
                                if (er > 0) c->socks[i].ep = (unsigned int)(unsigned long long)er;
                                else { status = -12; break; }
                            }
                            {
                                /* 规范 §5.4/§6: VMO 固定 16 KiB (vmo.asm)。
                                 * create 返回 64 位恒等基址 (内核高半区, 符号解释
                                 * 为负 — 不能用 >0 判成功)。vmo.asm 不返回槽号,
                                 * 用 getaddr(10) 逐一探测匹配求槽号 (规范 N6:
                                 * 槽号即 VMO 能力句柄, 随应答交予应用)。 */
                                long long vr = sys_call(SYS_VMO_CREATE, 4, 0, 0, 0);
                                c->socks[i].vmo = 0;
                                c->socks[i].vmo_base = 0;
                                if (vr != 0 && vr != -1) {
                                    int s;
                                    c->socks[i].vmo_base = (unsigned long long)vr;
                                    for (s = 0; s < 8; s++) {
                                        long long gr = sys_call(10, s, 0, 0, 0);
                                        if (gr != -1
                                            && (unsigned long long)gr == c->socks[i].vmo_base) {
                                            c->socks[i].vmo = (unsigned int)s;
                                            break;
                                        }
                                    }
                                }
                            }
                            {
                                /* 初始化环头 (规范 §5.4): magic + ringsz,
                                 * 双环位置全 0 = 空。VMO 恒等映射, 直接读写。 */
                                unsigned char *vb =
                                    (unsigned char *)(unsigned long long)c->socks[i].vmo_base;
                                if (vb) {
                                    ns_ring_wr32(vb, NS_RING_MAGIC, NS_RING_MAGIC_V);
                                    ns_ring_wr32(vb, NS_RING_RINGSZ, NS_RING_HALF);
                                }
                            }
                            c->socks[i].used = 1;
                            /* 规范 §5.3: 应答带回套接字端点能力与共享内存对象能力。
                             * value = 服务端端点令牌 (CONNECT arg0 匹配用, 既有约定);
                             * IPC cap 字段 = grant 给应用的套接字端点能力 (数据面门铃);
                             * VMO 槽号由应用扫描 getaddr 定位 'NSR1' 环头。
                             * [已记录偏差] v1 内核网关只桥接主端点, CONNECT 等控制
                             * 操作仍走主端点 (规范 §5.3 要求发套接字端点)。 */
                            value = c->socks[i].ep;
                            resp_cap = c->socks[i].ep;
                            break;
                        }
                    }
                    if (i == NS_SOCK_MAX) status = -12; /* ENOMEM */
                } else if (op == NS_OP_CONNECT) {
                    sys_call(SYS_WRITE, 21, (long long)(unsigned long long)"CCC\n", 4, 0);
                    /* TCP 连接 (规范 §5.3) */
                    int i;
                    for (i = 0; i < NS_SOCK_MAX; i++) {
                        if (c->socks[i].used && c->socks[i].ep == arg0) {
                            {
                                unsigned char ipb[4];
                                ipb[0] = (unsigned char)(ipv4 & 0xFF);
                                ipb[1] = (unsigned char)((ipv4 >> 8) & 0xFF);
                                ipb[2] = (unsigned char)((ipv4 >> 16) & 0xFF);
                                ipb[3] = (unsigned char)((ipv4 >> 24) & 0xFF);
                                memcpy(c->socks[i].pcb.remote_ip, ipb, 4);
                            }
                            c->socks[i].pcb.remote_port = port;
                            /* [fix] 本地端口必须非零 (sport=0 的 SYN 非法)。
                             * 按递增计数器分配临时端口: 槽位复用后 40100+i
                             * 会与 slirp 中未消亡的旧连接同元组, 新 SYN 被
                             * 裸 ACK (无 SYN-ACK), 连接永远建不起来。 */
                            c->socks[i].pcb.local_port =
                                (uint16_t)(40100u + (c->next_port++ & 0xFFu));
                            status = net_tcp_connect(&c->socks[i].pcb, plat_now(c));
                            break;
                        }
                    }
                    if (i == NS_SOCK_MAX) {
                        status = -9; /* EBADF */
                    }
                } else if (op == NS_OP_CLOSE) {
                    int i;
                    for (i = 0; i < NS_SOCK_MAX; i++) {
                        if (c->socks[i].used && c->socks[i].ep == arg0) {
                            net_tcp_close(&c->socks[i].pcb);
                            c->socks[i].used = 0;
                            break;
                        }
                    }
                    if (i == NS_SOCK_MAX) status = -9;
                } else if (op == NS_OP_STATUS) {
                    /* 链路与地址配置状态 (规范 §5.3) */
                    value = 0x00000001; /* 链路 up */
                } else if (op == NS_OP_DATA) {
                    /* 数据面 (规范 §5.4 环的 IPC 承载):
                     * 应用→栈: arg0 = socket 端点 (在 msg[4..7]), 消息体 = 数据 (msg+8) */
                    int i;
                    unsigned int data_ep = tag;  /* dl_main 把 sock_ep 放在 msg[4..7] */
                    for (i = 0; i < NS_SOCK_MAX; i++) {
                        if (c->socks[i].used && c->socks[i].ep == data_ep) {
                            unsigned int dlen = len_out > 8 ? len_out - 8 : 0;
                            if (dlen > 0 && dlen <= 512) {
                                status = net_tcp_send(&c->socks[i].pcb,
                                                     c->msg + 8, (unsigned short)dlen);
                            } else {
                                status = -22;
                            }
                            break;
                        }
                    }
                    if (i == NS_SOCK_MAX) status = -9;
                } else {
                    status = -22; /* EINVAL */
                }

                resp[4] = (unsigned char)(status & 0xFF);
                resp[5] = (unsigned char)((status >> 8) & 0xFF);
                resp[6] = (unsigned char)((status >> 16) & 0xFF);
                resp[7] = (unsigned char)((status >> 24) & 0xFF);
                resp[12] = (unsigned char)(value & 0xFF);
                resp[13] = (unsigned char)((value >> 8) & 0xFF);
                resp[14] = (unsigned char)((value >> 16) & 0xFF);
                resp[15] = (unsigned char)((value >> 24) & 0xFF);
                /* [debug] 魔数: 证明应答来自 netstack */
                resp[20] = 'N'; resp[21] = 'S'; resp[22] = 'T';
                /* [debug] 应答标记: 轨迹记 's'(SOCKET) 'c'(CONNECT) */
                if (op == NS_OP_SOCKET) ns_trace('s');
                else if (op == NS_OP_CONNECT) ns_trace('c');

                sys_call(SYS_IPC_SEND, (long long)c->main_ep,
                         (long long)(unsigned long long)resp, 48,
                         (long long)resp_cap);
                c->skip_recv = 1;  /* 应答回发, 跳过下一轮收防自激 */
            }
            }
        }

        /* 规范 §5.4 通知: 轮询各套接字端点的门铃 (非阻塞)。
         * 通道双向共享: app 发 TXAVAIL, 栈发 RXAVAIL;
         * 各自按 op 过滤, 丢弃自己的回声。 */
        {
            int si;
            for (si = 0; si < NS_SOCK_MAX; si++) {
                if (!c->socks[si].used || !c->socks[si].vmo_base) continue;
                for (;;) {
                    unsigned long long blen = 0;
                    unsigned int bcap = 0;
                    long long br;
                    unsigned char bmsg[48];
                    unsigned int bop;
                    unsigned char *vb;
                    unsigned w, r;
                    {
                        register long long cap_ptr __asm__("r8") =
                            (long long)(unsigned long long)&bcap;
                        __asm__ volatile (
                            "int $0x80"
                            : "=a"(br)
                            : "a"((long long)SYS_IPC_RECV_NB),
                              "D"((long long)c->socks[si].ep),
                              "S"((long long)(unsigned long long)bmsg),
                              "d"((long long)(unsigned long long)&blen),
                              "r"(cap_ptr)
                            : "%rcx", "%r11", "memory");
                    }
                    if (br != 0) break;              /* 通道空 */
                    bop = (unsigned int)bmsg[0]
                        | ((unsigned int)bmsg[1] << 8)
                        | ((unsigned int)bmsg[2] << 16)
                        | ((unsigned int)bmsg[3] << 24);
                    if (bop == NS_OP_RXAVAIL) continue;  /* 自己的回声 */
                    /* TXAVAIL (或 app 消息): 排空发送环 */
                    vb = (unsigned char *)(unsigned long long)c->socks[si].vmo_base;
                    w = ns_ring_rd32(vb, NS_RING_SND_W);
                    r = ns_ring_rd32(vb, NS_RING_SND_R);
                    if (!ns_ring_sane(w, r)) {
                        /* 规范 §5.4: 位置越界/回退 = 应用出错, 关闭套接字 */
                        net_tcp_close(&c->socks[si].pcb);
                        c->socks[si].used = 0;
                        break;
                    }
                    while (w > r) {
                        unsigned char stage[512];
                        unsigned n = w - r;
                        int sr;
                        if (n > sizeof(stage)) n = sizeof(stage);
                        if (n > sizeof(c->socks[si].pcb.tx_buf))
                            n = sizeof(c->socks[si].pcb.tx_buf);
                        ns_ring_get(vb, NS_RING_TX_OFF, r, stage, n);
                        sr = net_tcp_send(&c->socks[si].pcb, stage,
                                          (unsigned short)n);
                        if (sr != TCP_OK) break;     /* 连接未就绪/出错 */
                        r += n;
                        ns_ring_wr32(vb, NS_RING_SND_R, r);
                    }
                }
            }
        }

        /* 协议栈轮询 */
        {
            int handled = net_stack_poll(&c->stack);
            if (handled == 0) {
                sys_call(SYS_SLEEP, 1, 0, 0, 0);
            } else {
                sys_call(SYS_YIELD, 0, 0, 0, 0);
            }
        }

        /* 数据面 (规范 §5.4): TCP 收到的字节写入套接字 VMO 接收环,
         * 推进 rcv_wpos, 再向 app 发 RXAVAIL 通知。 */
        {
            int i;
            for (i = 0; i < NS_SOCK_MAX; i++) {
                if (c->socks[i].used && c->socks[i].pcb.rx_len > 0
                    && c->socks[i].vmo_base) {
                    unsigned char *vb =
                        (unsigned char *)(unsigned long long)c->socks[i].vmo_base;
                    unsigned w = ns_ring_rd32(vb, NS_RING_RCV_W);
                    unsigned r = ns_ring_rd32(vb, NS_RING_RCV_R);
                    unsigned n = c->socks[i].pcb.rx_len;
                    if (ns_ring_sane(w, r)
                        && w - r + n <= (unsigned)NS_RING_HALF) {
                        ns_ring_put(vb, NS_RING_RX_OFF, w,
                                    c->socks[i].pcb.rx_buf, n);
                        ns_ring_wr32(vb, NS_RING_RCV_W, w + n);
                        /* §5.4 通知: 环由空变非空, 发一条门铃 */
                        {
                            unsigned char bell[48];
                            memset(bell, 0, sizeof(bell));
                            bell[0] = (unsigned char)(NS_OP_RXAVAIL & 0xFF);
                            bell[1] = (unsigned char)((NS_OP_RXAVAIL >> 8) & 0xFF);
                            sys_call(SYS_IPC_SEND, (long long)c->socks[i].ep,
                                     (long long)(unsigned long long)bell, 48, 0);
                        }
                    }
                    /* 环满/位置非法: 本批丢弃 (校验失败按 §5.4 属应用出错;
                     * v1 响应远小于环容量, 实际不会触发) */
                    c->socks[i].pcb.rx_len = 0;
                }
            }
        }
    }

out:
    sys_call(SYS_EXIT, 0, 0, 0, 0);
    for (;;) { }
}
