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

/* 收 socket 端点消息 (非阻塞) */
static int sock_recv(unsigned int ep, unsigned char *buf,
                     unsigned long long *len_out) {
    unsigned int cap_out = 0;
    long long r;
    register long long cap_ptr __asm__("r8") = (long long)(unsigned long long)&cap_out;
    __asm__ volatile ("int $0x80"
        : "=a"(r)
        : "a"((long long)SYS_IPC_RECV_NB), "D"((long long)ep),
          "S"((long long)(unsigned long long)buf),
          "d"((long long)(unsigned long long)len_out),
          "r"(cap_ptr)
        : "%rcx", "%r11", "memory");
    return (int)r;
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
                        unsigned int want_op, unsigned long long *len_out) {
    for (int tries = 0; tries < 300; tries++) {
        *len_out = 0;
        if (sock_recv(ep, buf, len_out) == 0) {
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
        /* 收应答: 验证魔数+op, 丢弃外来消息 */
        if (recv_ns_resp(ns_main, msg, NS_OP_SOCKET, &len_out) != 0) {
            sys_call(SYS_WRITE, DL_LOG_FD, (long long)(unsigned long long)"DL SOCK FAIL\n", 14, 0);
            goto out;
        }
        op = parse_resp(msg, &status, &value);
        if (status != 0 || value == 0) {
            sys_call(SYS_WRITE, DL_LOG_FD, (long long)(unsigned long long)"DL SOCK FAIL\n", 14, 0);
            goto out;
        }
        unsigned int sock_ep = value;

        /* CONNECT */
        build_req(req, NS_OP_CONNECT, 2, sock_ep, 0, HTTP_IP, HTTP_PORT, 0);
        sock_send(ns_main, req, 48);
        if (recv_ns_resp(ns_main, msg, NS_OP_CONNECT, &len_out) != 0) {
            sys_call(SYS_WRITE, DL_LOG_FD, (long long)(unsigned long long)"DL CONN FAIL\n", 14, 0);
            goto out;
        }
        op = parse_resp(msg, &status, &value);
        if (status != 0) {
            sys_call(SYS_WRITE, DL_LOG_FD, (long long)(unsigned long long)"DL CONN FAIL\n", 14, 0);
            goto out;
        }

        /* HTTP GET 请求 */
        {
            unsigned char get_req[256];
            int n = snprintf_hello(get_req, sizeof(get_req), "/pkg/index.pkg");
            /* DATA 操作: op@0, arg0=sock_ep, 消息体=数据 */
            memset(msg, 0, 64);
            msg[0] = NS_OP_DATA & 0xFF; msg[1] = (NS_OP_DATA >> 8) & 0xFF;
            msg[2] = (NS_OP_DATA >> 16) & 0xFF; msg[3] = (NS_OP_DATA >> 24) & 0xFF;
            msg[4] = sock_ep & 0xFF; msg[5] = (sock_ep >> 8) & 0xFF;
            msg[6] = (sock_ep >> 16) & 0xFF; msg[7] = (sock_ep >> 24) & 0xFF;
            memcpy(msg + 8, get_req, n);
            sock_send(ns_main, msg, 8 + n);
        }

        /* 收 HTTP 响应 (数据面: 栈→应用 经 socket 端点) */
        {
            int total = 0;
            int rounds = 0;
            while (rounds < 100) {
                len_out = 0;
                int r = sock_recv(sock_ep, msg, &len_out);
                if (r == 0 && len_out > 4) {
                    total += (int)(len_out - 4);
                    rounds = 0;
                    if (total > 512) break;
                } else {
                    sys_call(SYS_SLEEP, 10, 0, 0, 0);
                    rounds++;
                }
            }
            if (total > 0) {
                sys_call(SYS_WRITE, DL_LOG_FD, (long long)(unsigned long long)"DL READY\n", 9, 0);
            } else {
                sys_call(SYS_WRITE, DL_LOG_FD, (long long)(unsigned long long)"DL NO DATA\n", 11, 0);
            }
        }
    }

out:
    sys_call(SYS_EXIT, 0, 0, 0, 0);
    for (;;) { }
}


