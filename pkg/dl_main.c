/* pkg/dl_main.c — 包管理器下载进程 (Ring3, 规范 §3)
 *
 * 规范 §3: 下载进程只负责从服务器取回数据, 不写 store。
 * 持有: 网络端点 (socket), 以及向验证进程传数据的端点。
 * 不持有文件系统端点。
 *
 * 流程: 取 netstack 主端点 → SOCKET(TCP) → CONNECT → DATA(HTTP GET)
 *       → 收响应 → 传给验证进程
 *
 * 产物: 平坦二进制, 位置无关, 入口 dl_main, 不依赖 .bss。
 */
#include <stdint.h>

/* ---- 系统调用号 ---- */
#define SYS_WRITE      1
#define SYS_IPC_SEND   4
#define SYS_IPC_RECV_NB 29
#define SYS_SLEEP      14
#define SYS_BRK        15
#define SYS_CAP_GET    27
#define SYS_EXIT       60

/* fd14 -> 屏幕第 33 行 (专用行) */
#define DL_LOG_FD     16

/* socket 操作 (规范 §5.3) */
#define NS_OP_SOCKET  1
#define NS_OP_CONNECT 2
#define NS_OP_DATA    6
#define NS_OP_TXAVAIL 7    /* 规范 §5.4 通知: TX 环有数据 (app→栈) */
#define NS_OP_RXAVAIL 8    /* 规范 §5.4 通知: RX 环有数据 (栈→app) */

/* 规范 §5.4/§6: 套接字 VMO 环形缓冲布局 (与 netstack_main.c 一致) */
#define NS_VMO_SIZE   16384
#define NS_RING_HDR   64
#define NS_RING_HALF  ((NS_VMO_SIZE - NS_RING_HDR) / 2)   /* 8160 */
#define NS_RING_TX_OFF NS_RING_HDR
#define NS_RING_RX_OFF (NS_RING_HDR + NS_RING_HALF)
#define NS_RING_MAGIC  0
#define NS_RING_SND_W  4
#define NS_RING_SND_R  8
#define NS_RING_RCV_W  12
#define NS_RING_RCV_R  16
#define NS_RING_RINGSZ 20
#define NS_RING_MAGIC_V 0x3152534Eu   /* 'NSR1' 小端 */

/* vmo.asm: 10 = getaddr(槽号) → 64 位恒等基址 */
#define SYS_VMO_GETADDR 10

/* netstack 主端点 role */
#define ROLE_NS_MAIN  11

/* HTTP 服务器配置 (静态, 规范 5.1) */
static const uint8_t HTTP_IP[4] = {10, 0, 2, 2};  /* QEMU 用户网络网关 */
#define HTTP_PORT  8080

#ifndef NULL
#define NULL ((void*)0)
#endif

/* ---- 极简运行时 ---- */
static void *memcpy(void *d, const void *s, unsigned int n) {
    unsigned char *dp = d; const unsigned char *sp = s; unsigned int i = 0;
    while (i < n) { dp[i] = sp[i]; i++; } return d;
}
static void *memset(void *d, int c, unsigned int n) {
    unsigned char *dp = d; unsigned int i = 0;
    while (i < n) { dp[i] = (unsigned char)c; i++; } return d;
}

static inline long long sys_call(long long nr, long long a1, long long a2,
                                 long long a3, long long a4) {
    long long ret;
    register long long r10 __asm__("r10") = a4;
    __asm__ volatile ("int $0x80"
        : "=a"(ret) : "a"(nr), "D"(a1), "S"(a2), "d"(a3), "r"(r10)
        : "%rcx", "%r11", "memory");
    return ret;
}

/* 收 socket 端点消息 (非阻塞); cap_out 带回随行能力 (规范 N6), 可为 NULL */
static int sock_recv_cap(unsigned int ep, unsigned char *buf,
                         unsigned long long *len_out, unsigned int *cap_out) {
    unsigned int cap_tmp = 0;
    long long r;
    if (!cap_out) cap_out = &cap_tmp;
    register long long cap_ptr __asm__("r8") = (long long)(unsigned long long)cap_out;
    __asm__ volatile ("int $0x80"
        : "=a"(r)
        : "a"((long long)SYS_IPC_RECV_NB), "D"((long long)ep),
          "S"((long long)(unsigned long long)buf),
          "d"((long long)(unsigned long long)len_out),
          "r"(cap_ptr)
        : "%rcx", "%r11", "memory");
    return (int)r;
}

/* 收 socket 端点消息 (非阻塞, 不取能力) */
static int sock_recv(unsigned int ep, unsigned char *buf,
                     unsigned long long *len_out) {
    return sock_recv_cap(ep, buf, len_out, (unsigned int *)0);
}

/* 发 socket 端点消息 */
static int sock_send(unsigned int ep, const unsigned char *buf, unsigned int len) {
    long long r = sys_call(SYS_IPC_SEND, (long long)ep,
                           (long long)(unsigned long long)buf, (long long)len, 0);
    return (int)r;
}

/* 构造 48B 控制面请求 */
static void build_req(unsigned char *req, unsigned int op, unsigned int tag,
                      unsigned int arg0, unsigned int arg1,
                      const uint8_t *ipv4, unsigned int port, unsigned int flags) {
    memset(req, 0, 48);
    req[0] = op & 0xFF; req[1] = (op >> 8) & 0xFF;
    req[2] = (op >> 16) & 0xFF; req[3] = (op >> 24) & 0xFF;
    req[4] = tag & 0xFF; req[5] = (tag >> 8) & 0xFF;
    req[6] = (tag >> 16) & 0xFF; req[7] = (tag >> 24) & 0xFF;
    req[8] = arg0 & 0xFF; req[9] = (arg0 >> 8) & 0xFF;
    req[10] = (arg0 >> 16) & 0xFF; req[11] = (arg0 >> 24) & 0xFF;
    req[12] = arg1 & 0xFF; req[13] = (arg1 >> 8) & 0xFF;
    req[14] = (arg1 >> 16) & 0xFF; req[15] = (arg1 >> 24) & 0xFF;
    if (ipv4) {
        memcpy(req + 16, ipv4, 4);
    }
    req[20] = port & 0xFF; req[21] = (port >> 8) & 0xFF;
    req[22] = flags & 0xFF; req[23] = (flags >> 8) & 0xFF;
}

/* 收 netstack 控制面应答: 通道是共享 FIFO, 会混入外来消息。
 * 只接受魔数 NST@20 且 op 匹配的应答, 其余丢弃重收 (与内核 rust_snap_call 同模式)。
 * 超时返回 -1。 */
static int recv_ns_resp(unsigned int ep, unsigned char *buf,
                        unsigned int want_op, unsigned long long *len_out,
                        unsigned int *cap_out) {
    for (int tries = 0; tries < 300; tries++) {
        *len_out = 0;
        if (sock_recv_cap(ep, buf, len_out, cap_out) == 0) {
            int ok_magic = (buf[20] == 'N' && buf[21] == 'S' && buf[22] == 'T');
            int ok_op = ((unsigned int)buf[0] == (want_op & 0xFFu));
            if (ok_magic && ok_op) return 0;
            /* 外来消息: 丢弃, 继续收 */
        }
        sys_call(SYS_SLEEP, 1, 0, 0, 0);
    }
    return -1;
}

/* 解析 48B 应答: op@0 status@4 tag@8 value@12 */
static int parse_resp(const unsigned char *resp, unsigned int *status, unsigned int *value) {
    unsigned int op = resp[0] | (resp[1] << 8) | (resp[2] << 16) | (resp[3] << 24);
    *status = resp[4] | (resp[5] << 8) | (resp[6] << 16) | (resp[7] << 24);
    *value = resp[12] | (resp[13] << 8) | (resp[14] << 16) | (resp[15] << 24);
    return (int)op;
}

static int snprintf_hello(char *dst, unsigned int cap, const char *path) {
    const char *p = "GET ";
    unsigned int o = 0;
    while (*p && o + 1 < cap) { dst[o++] = *p++; }
    while (*path && o + 1 < cap) { dst[o++] = *path++; }
    p = " HTTP/1.1\r\nHost: 10.0.2.2\r\nConnection: close\r\n\r\n";
    while (*p && o + 1 < cap) { dst[o++] = *p++; }
    dst[o] = 0;
    return (int)o;
}

/* ---- 规范 §5.4 环形缓冲客户端助手 (与 netstack_main.c 布局一致) ---- */
static unsigned ns_rd32(unsigned char *base, unsigned off) {
    return (unsigned)base[off] | ((unsigned)base[off + 1] << 8)
         | ((unsigned)base[off + 2] << 16) | ((unsigned)base[off + 3] << 24);
}

static void ns_wr32(unsigned char *base, unsigned off, unsigned v) {
    base[off] = (unsigned char)(v & 0xFF);
    base[off + 1] = (unsigned char)((v >> 8) & 0xFF);
    base[off + 2] = (unsigned char)((v >> 16) & 0xFF);
    base[off + 3] = (unsigned char)((v >> 24) & 0xFF);
}

/* 向发送环写 n 字节并推进 snd_wpos (调用方先验容量) */
static void ns_tx_put(unsigned char *base, const unsigned char *src, unsigned n) {
    unsigned w = ns_rd32(base, NS_RING_SND_W);
    unsigned idx = w % (unsigned)NS_RING_HALF;
    unsigned tail = (unsigned)NS_RING_HALF - idx;
    if (n <= tail) {
        memcpy(base + NS_RING_TX_OFF + idx, src, n);
    } else {
        memcpy(base + NS_RING_TX_OFF + idx, src, tail);
        memcpy(base + NS_RING_TX_OFF, src + tail, n - tail);
    }
    ns_wr32(base, NS_RING_SND_W, w + n);
}

/* 从接收环取走全部可读字节, 返回字节数 (v1 只计数) */
static unsigned ns_rx_drain(unsigned char *base) {
    unsigned w = ns_rd32(base, NS_RING_RCV_W);
    unsigned r = ns_rd32(base, NS_RING_RCV_R);
    if (w < r || w - r > (unsigned)NS_RING_HALF) return 0;  /* 位置非法 */
    ns_wr32(base, NS_RING_RCV_R, w);
    return w - r;
}

void dl_main(void) {
    unsigned char *heap;
    unsigned char msg[64];      /* 收发缓冲 */
    unsigned char req[48];       /* 控制面请求 */
    unsigned long long len_out;
    unsigned int status, value;
    int op;

    /* 堆 (规范 §10) */
    heap = (unsigned char *)sys_call(SYS_BRK, (long long)4096, 0, 0, 0);
    if ((long long)(unsigned long long)heap == (long long)-1) {
        sys_call(SYS_WRITE, DL_LOG_FD, (long long)(unsigned long long)"DL NO HEAP\n", 11, 0);
        goto out;
    }

    /* 取 netstack 主端点 */
    {
        long long r = sys_call(SYS_CAP_GET, (long long)ROLE_NS_MAIN, 0, 0, 0);
        if (r <= 0 || r == (long long)-1) {
            sys_call(SYS_WRITE, DL_LOG_FD, (long long)(unsigned long long)"DL NO NS\n", 9, 0);
            goto out;
        }
        unsigned int ns_main = (unsigned int)(unsigned long long)r;

        /* SOCKET (TCP) */
        build_req(req, NS_OP_SOCKET, 1, 0, 0, NULL, 0, 0);
        sock_send(ns_main, req, 48);
        /* 收应答: 验证魔数+op, 丢弃外来消息。
         * 规范 §5.3: 应答带回套接字端点能力 (IPC cap 字段) 与
         * 共享内存对象能力 (value = VMO 槽号)。 */
        {
            unsigned int sock_cap = 0;
            if (recv_ns_resp(ns_main, msg, NS_OP_SOCKET, &len_out, &sock_cap) != 0) {
                sys_call(SYS_WRITE, DL_LOG_FD, (long long)(unsigned long long)"DL SOCK FAIL\n", 14, 0);
                goto out;
            }
            op = parse_resp(msg, &status, &value);
            if (status != 0 || sock_cap == 0 || value == 0) {
                sys_call(SYS_WRITE, DL_LOG_FD, (long long)(unsigned long long)"DL SOCK FAIL\n", 14, 0);
                goto out;
            }
            unsigned int sock_ep = value;      /* 控制面 arg0 匹配用 (服务端令牌) */
            unsigned int data_ep = sock_cap;   /* 数据面门铃用 (grant 的端点能力) */

            /* 规范 N6/§5.4: 扫描 VMO 槽定位 netstack 初始化的 'NSR1' 环。
             * v1 单套接字; 多套接字需内核真 VMO 能力 (已知限制)。 */
            unsigned char *vmo = (unsigned char *)0;
            {
                int s;
                for (s = 0; s < 8; s++) {
                    long long gr = sys_call(SYS_VMO_GETADDR, (long long)s, 0, 0, 0);
                    if (gr == -1 || gr == 0) continue;
                    unsigned char *vb = (unsigned char *)(unsigned long long)gr;
                    if (ns_rd32(vb, NS_RING_MAGIC) == NS_RING_MAGIC_V
                        && ns_rd32(vb, NS_RING_RINGSZ) == (unsigned)NS_RING_HALF) {
                        vmo = vb;
                        break;
                    }
                }
            }
            if (!vmo) {
                sys_call(SYS_WRITE, DL_LOG_FD, (long long)(unsigned long long)"DL NO VMO\n", 10, 0);
                goto out;
            }

            /* CONNECT */
            build_req(req, NS_OP_CONNECT, 2, sock_ep, 0, HTTP_IP, HTTP_PORT, 0);
            sock_send(ns_main, req, 48);
            if (recv_ns_resp(ns_main, msg, NS_OP_CONNECT, &len_out, (unsigned int *)0) != 0) {
                sys_call(SYS_WRITE, DL_LOG_FD, (long long)(unsigned long long)"DL CONN FAIL\n", 14, 0);
                goto out;
            }
            op = parse_resp(msg, &status, &value);
            if (status != 0) {
                sys_call(SYS_WRITE, DL_LOG_FD, (long long)(unsigned long long)"DL CONN FAIL\n", 14, 0);
                goto out;
            }

        /* HTTP GET 请求 (规范 §5.4 数据面: 写发送环 + TXAVAIL 门铃) */
        {
            unsigned char get_req[256];
            int n = snprintf_hello(get_req, sizeof(get_req), "/pkg/index.pkg");
            unsigned w = ns_rd32(vmo, NS_RING_SND_W);
            unsigned r = ns_rd32(vmo, NS_RING_SND_R);
            if (w < r || (w - r) + (unsigned)n > (unsigned)NS_RING_HALF) {
                sys_call(SYS_WRITE, DL_LOG_FD, (long long)(unsigned long long)"DL RING FULL\n", 13, 0);
                goto out;
            }
            ns_tx_put(vmo, get_req, (unsigned)n);
            /* 门铃 (规范 §5.4): 环由空变非空, 通知协议栈 */
            memset(msg, 0, 48);
            msg[0] = (unsigned char)(NS_OP_TXAVAIL & 0xFF);
            msg[1] = (unsigned char)((NS_OP_TXAVAIL >> 8) & 0xFF);
            sock_send(data_ep, msg, 48);
        }

        /* 收 HTTP 响应 (规范 §5.4: RX 环为事实, 门铃为加速)。
         * 共享 FIFO 里门铃可能被任意一方收走, 故空闲轮次既查环
         * 又重发未排空的 TX 门铃, 保证前进性。 */
        {
            int total = 0;
            int rounds = 0;
            while (rounds < 100) {
                unsigned long long blen = 0;
                int r = sock_recv(data_ep, msg, &blen);
                if (r == 0) {
                    unsigned bop = (unsigned)msg[0] | ((unsigned)msg[1] << 8)
                                 | ((unsigned)msg[2] << 16) | ((unsigned)msg[3] << 24);
                    if (bop == NS_OP_RXAVAIL) {
                        int got = (int)ns_rx_drain(vmo);
                        if (got > 0) {
                            total += got;
                            rounds = 0;
                            if (total > 512) break;
                        }
                    }
                    /* TXAVAIL 回声或其他消息: 忽略 */
                    continue;
                }
                /* 空闲: 查环 + 重发未排空的 TX 门铃 */
                {
                    int got = (int)ns_rx_drain(vmo);
                    if (got > 0) {
                        total += got;
                        rounds = 0;
                        if (total > 512) break;
                    }
                }
                if (ns_rd32(vmo, NS_RING_SND_W) > ns_rd32(vmo, NS_RING_SND_R)) {
                    memset(msg, 0, 48);
                    msg[0] = (unsigned char)(NS_OP_TXAVAIL & 0xFF);
                    msg[1] = (unsigned char)((NS_OP_TXAVAIL >> 8) & 0xFF);
                    sock_send(data_ep, msg, 48);
                }
                sys_call(SYS_SLEEP, 10, 0, 0, 0);
                rounds++;
            }
            if (total > 0) {
                sys_call(SYS_WRITE, DL_LOG_FD, (long long)(unsigned long long)"DL READY\n", 9, 0);
            } else {
                sys_call(SYS_WRITE, DL_LOG_FD, (long long)(unsigned long long)"DL NO DATA\n", 11, 0);
            }
        }
        }
    }

out:
    sys_call(SYS_EXIT, 0, 0, 0, 0);
    for (;;) { }
}


