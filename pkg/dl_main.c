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
#define NS_OP_CLOSE   4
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

/* 控制面发送 (内核 NS 网关: 同一时刻只允许一条在途请求, 忙时返回 -1
 * 让调用方重试 — 规范 N10)。有限次重试后放弃。 */
static int ctl_send_retry(unsigned int ep, const unsigned char *buf,
                          unsigned int len) {
    for (int i = 0; i < 3000; i++) {  /* [89 轮] 慢主机容忍 */
        int r = sock_send(ep, buf, len);
        if (r == 0) {
            return 0;
        }
        sys_call(SYS_SLEEP, 0, 1, 0, 0);
    }
    return -1;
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
    int ndisc = 0;
    unsigned char last_op = 0, m0 = 0, m1 = 0, m2 = 0;
    for (int tries = 0; tries < 3000; tries++) {  /* [89 轮] 慢主机容忍: 3s→30s */
        /* [debug] 每 50 轮打心跳到 fd11/行28 */
        if ((tries % 50) == 49)
            sys_call(SYS_WRITE, 11, (long long)(unsigned long long)"*\n", 2, 0);
        *len_out = 0;
        if (sock_recv_cap(ep, buf, len_out, cap_out) == 0) {
            int ok_magic = (buf[20] == 'N' && buf[21] == 'S' && buf[22] == 'T');
            int ok_op = ((unsigned int)buf[0] == (want_op & 0xFFu));
            if (ok_magic && ok_op) return 0;
            /* 外来消息: 丢弃, 继续收 (记录最后一条, 供失败诊断) */
            ndisc++; last_op = buf[0]; m0 = buf[20]; m1 = buf[21]; m2 = buf[22];
        }
        sys_call(SYS_SLEEP, 0, 1, 0, 0);
    }
    /* [debug] 失败时报告 (全十六进制): DH <ndisc3> <op> <m0><m1><m2> */
    {
        const char *hx = "0123456789ABCDEF";
        char d[20];
        d[0] = 'D'; d[1] = 'H'; d[2] = ' ';
        d[3] = hx[(ndisc / 100) % 10];
        d[4] = hx[(ndisc / 10) % 10];
        d[5] = hx[ndisc % 10];
        d[6] = ' ';
        d[7] = hx[(last_op >> 4) & 0xF]; d[8] = hx[last_op & 0xF];
        d[9] = ' ';
        d[10] = hx[(m0 >> 4) & 0xF]; d[11] = hx[m0 & 0xF];
        d[12] = hx[(m1 >> 4) & 0xF]; d[13] = hx[m1 & 0xF];
        d[14] = hx[(m2 >> 4) & 0xF]; d[15] = hx[m2 & 0xF];
        d[16] = '\n';
        sys_call(SYS_WRITE, DL_LOG_FD, (long long)(unsigned long long)d, 17, 0);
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

/* 从接收环取走全部可读字节追加到 dst+*off, 返回本次字节数 (规范 §5.4) */
static unsigned ns_rx_drain(unsigned char *base, unsigned char *dst,
                            unsigned cap, unsigned *off) {
    unsigned w = ns_rd32(base, NS_RING_RCV_W);
    unsigned r = ns_rd32(base, NS_RING_RCV_R);
    if (w < r || w - r > (unsigned)NS_RING_HALF) return 0;  /* 位置非法 */
    {
        unsigned n = w - r;
        unsigned idx = r % (unsigned)NS_RING_HALF;
        unsigned tail = (unsigned)NS_RING_HALF - idx;
        unsigned room = cap - *off;
        if (n > room) n = room;
        if (n <= tail) {
            memcpy(dst + *off, base + NS_RING_RX_OFF + idx, n);
        } else {
            memcpy(dst + *off, base + NS_RING_RX_OFF + idx, tail);
            memcpy(dst + *off + tail, base + NS_RING_RX_OFF, n - tail);
        }
        *off += n;
        ns_wr32(base, NS_RING_RCV_R, r + (w - r));  /* 全部取走 */
        return n;
    }
}

/* 在响应缓冲里找头部分隔 \r\n\r\n, 返回响应体偏移 (无则 0) */
static unsigned http_body_off(const unsigned char *resp, unsigned len) {
    unsigned i;
    for (i = 0; i + 3 < len; i++) {
        if (resp[i] == 0x0D && resp[i + 1] == 0x0A
            && resp[i + 2] == 0x0D && resp[i + 3] == 0x0A)
            return i + 4;
    }
    return 0;
}

/* http_fetch: 完整一次 HTTP GET (规范 §5.3/§5.4):
 * SOCKET → 定位 'NSR1' 环 → CONNECT → 写发送环+门铃 → 收响应 → CLOSE。
 * 响应整体写入 resp (≤resp_cap), 返回响应总字节数; 失败返回 -1。
 * skip_vmo 非空时扫描跳过该环 (前一次 GET 的旧环)。 */
static int http_fetch(unsigned int ns_main, const char *path,
                      unsigned char *resp, unsigned resp_cap,
                      unsigned char *skip_vmo, unsigned char **used_vmo) {
    unsigned char msg[48];
    unsigned char req[48];
    unsigned long long len_out;
    unsigned int status, value;
    unsigned int sock_ep, data_ep;
    unsigned char *vmo = (unsigned char *)0;

    /* SOCKET (TCP) */
    build_req(req, NS_OP_SOCKET, 1, 0, 0, NULL, 0, 0);
    if (ctl_send_retry(ns_main, req, 48) != 0) return -18;
    {
        unsigned int sock_cap = 0;
        if (recv_ns_resp(ns_main, msg, NS_OP_SOCKET, &len_out, &sock_cap) != 0)
            return -11;
        (void)parse_resp(msg, &status, &value);
        if (status != 0 || sock_cap == 0 || value == 0) return -12;
        sock_ep = value;
        data_ep = sock_cap;
    }

    /* 扫描 VMO 槽定位 'NSR1' 环 (跳过旧环) */
    {
        int s;
        for (s = 0; s < 8; s++) {
            long long gr = sys_call(SYS_VMO_GETADDR, (long long)s, 0, 0, 0);
            if (gr == -1 || gr == 0) continue;
            {
                unsigned char *vb = (unsigned char *)(unsigned long long)gr;
                if (vb == skip_vmo) continue;
                if (ns_rd32(vb, NS_RING_MAGIC) == NS_RING_MAGIC_V
                    && ns_rd32(vb, NS_RING_RINGSZ) == (unsigned)NS_RING_HALF) {
                    vmo = vb;
                    if (used_vmo) *used_vmo = vb;
                    break;
                }
            }
        }
    }
    if (!vmo) return -13;

    /* CONNECT */
    build_req(req, NS_OP_CONNECT, 2, sock_ep, 0, HTTP_IP, HTTP_PORT, 0);
    if (ctl_send_retry(ns_main, req, 48) != 0) return -19;
    if (recv_ns_resp(ns_main, msg, NS_OP_CONNECT, &len_out, (unsigned int *)0) != 0)
        return -14;
    (void)parse_resp(msg, &status, &value);
    if (status != 0) return -15;

    /* 写 GET 请求到发送环 + 门铃 */
    {
        unsigned char get_req[256];
        int n = snprintf_hello(get_req, sizeof(get_req), path);
        unsigned w = ns_rd32(vmo, NS_RING_SND_W);
        unsigned r = ns_rd32(vmo, NS_RING_SND_R);
        if (w < r || (w - r) + (unsigned)n > (unsigned)NS_RING_HALF) return -16;
        ns_tx_put(vmo, get_req, (unsigned)n);
        memset(msg, 0, 48);
        msg[0] = (unsigned char)(NS_OP_TXAVAIL & 0xFF);
        msg[1] = (unsigned char)((NS_OP_TXAVAIL >> 8) & 0xFF);
        sock_send(data_ep, msg, 48);
    }

    /* 收响应: 环为事实, 门铃为加速; 静默 10 轮且已有数据即收尾。
     * 预算放宽到 300 轮: 单线程测试服务器上一连接的保持会把本连接
     * 的响应拖迟十几秒。 */
    unsigned off = 0;
    {
        int rounds = 0;
        while (rounds < 900) {  /* [89 轮] 慢主机容忍: 30s→90s */
            unsigned long long blen = 0;
            int r = sock_recv(data_ep, msg, &blen);
            if (r == 0) {
                unsigned bop = (unsigned)msg[0] | ((unsigned)msg[1] << 8)
                             | ((unsigned)msg[2] << 16) | ((unsigned)msg[3] << 24);
                if (bop == NS_OP_RXAVAIL) {
                    if (ns_rx_drain(vmo, resp, resp_cap, &off) > 0) rounds = 0;
                }
                continue;
            }
            if (ns_rx_drain(vmo, resp, resp_cap, &off) > 0) { rounds = 0; }
            else if (off > 0) { rounds++; }
            else { rounds++; }
            if (ns_rd32(vmo, NS_RING_SND_W) > ns_rd32(vmo, NS_RING_SND_R)) {
                memset(msg, 0, 48);
                msg[0] = (unsigned char)(NS_OP_TXAVAIL & 0xFF);
                msg[1] = (unsigned char)((NS_OP_TXAVAIL >> 8) & 0xFF);
                sock_send(data_ep, msg, 48);
            }
            sys_call(SYS_SLEEP, 0, 10, 0, 0);
        }
        if (off == 0) return -17;
    }

    /* CLOSE (规范 §5.3), v1 服务器每连接一请求 */
    build_req(req, NS_OP_CLOSE, 3, sock_ep, 0, NULL, 0, 0);
    ctl_send_retry(ns_main, req, 48);   /* 应答滞后到, 留给下次 recv 过滤 */

    return (int)off;
}

void dl_main(void) {
    unsigned char *heap;
    unsigned char msg[64];      /* 收发缓冲 */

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

        /* ---- 两次 GET (规范 §8): 清单 → 解析 → 归档 ----
         * [已知竞态] 内核 NS 网关在途标记与应答路由存在时序窗口
         * (实测偶发请求被 X 拒绝/应答未达), fetch 失败整体重试。 */
        unsigned char *resp1 = heap;            /* 清单响应 */
        unsigned char *resp2 = heap + 512;      /* 归档响应 */
        unsigned char *arc = heap + 1024;       /* 归档净荷副本 */
        unsigned char *vmo1 = (unsigned char *)0;
        unsigned char sha32[32];
        unsigned int arc_len = 0;
        int n1 = -1;
        {
            int att;
            for (att = 0; att < 3 && n1 <= 0; att++) {
                if (att > 0) sys_call(SYS_SLEEP, 0, 20, 0, 0);
                vmo1 = (unsigned char *)0;
                n1 = http_fetch(ns_main, "/pkg/index.pkg", resp1, 512,
                                (unsigned char *)0, &vmo1);
            }
        }
        if (n1 <= 0) {
            char eb[16];
            unsigned v = (unsigned)(-n1);
            int p = 0;
            eb[p++] = 'D'; eb[p++] = 'L'; eb[p++] = ' '; eb[p++] = 'E'; eb[p++] = 'R'; eb[p++] = 'R'; eb[p++] = ' ';
            if (v == 0) { eb[p++] = '0'; }
            else { char dg[10]; int dn = 0; unsigned vv = v; while (vv) { dg[dn++] = (char)('0' + vv % 10); vv /= 10; } while (dn) eb[p++] = dg[--dn]; }
            eb[p++] = '\n';
            sys_call(SYS_WRITE, DL_LOG_FD, (long long)(unsigned long long)eb, (long long)p, 0);
            goto out;
        }
        {
            /* 清单: "PKG-MANIFEST1\n"(14) ver(4) issued(8) count(2)
             * entry: pathlen(2) path(pathlen) sha32(32) */
            unsigned boff = http_body_off(resp1, (unsigned)n1);
            unsigned char *m = resp1 + boff;
            unsigned mlen = (unsigned)n1 - boff;
            if (mlen < 78 || m[0] != 'P' || m[1] != 'K' || m[2] != 'G') {
                sys_call(SYS_WRITE, DL_LOG_FD, (long long)(unsigned long long)"DL BAD MANIFEST\n", 16, 0);
                goto out;
            }
            unsigned plen = (unsigned)m[28] | ((unsigned)m[29] << 8);
            if (plen == 0 || plen > 200 || 30 + plen + 32 > mlen) {
                sys_call(SYS_WRITE, DL_LOG_FD, (long long)(unsigned long long)"DL BAD ENTRY\n", 13, 0);
                goto out;
            }
            for (int i = 0; i < 32; i++) sha32[i] = m[30 + plen + i];
            /* 第二次 GET: "/" + path (仓库根) */
            char url[224];
            url[0] = '/';
            for (unsigned i = 0; i < plen; i++) url[1 + i] = (char)m[30 + i];
            url[1 + plen] = 0;
            int n2 = -1;
            {
                int att;
                for (att = 0; att < 3 && n2 <= 0; att++) {
                    if (att > 0) sys_call(SYS_SLEEP, 0, 20, 0, 0);
                    n2 = http_fetch(ns_main, url, resp2, 512, vmo1, &vmo1);
                }
            }
            if (n2 <= 0) {
                char eb[16];
                unsigned v = (unsigned)(-n2);
                int p = 0;
                eb[p++] = 'D'; eb[p++] = 'L'; eb[p++] = ' '; eb[p++] = 'A'; eb[p++] = 'R'; eb[p++] = 'R'; eb[p++] = ' ';
                if (v == 0) { eb[p++] = '0'; }
                else { char dg[10]; int dn = 0; unsigned vv = v; while (vv) { dg[dn++] = (char)('0' + vv % 10); vv /= 10; } while (dn) eb[p++] = dg[--dn]; }
                eb[p++] = '\n';
                sys_call(SYS_WRITE, DL_LOG_FD, (long long)(unsigned long long)eb, (long long)p, 0);
                goto out;
            }
            {
                unsigned boff2 = http_body_off(resp2, (unsigned)n2);
                arc_len = (unsigned)n2 - boff2;
                for (unsigned i = 0; i < arc_len; i++) arc[i] = resp2[boff2 + i];
            }
        }

        /* ---- 交接验证进程 (规范 §3: 数据经 VMO, 控制经 IPC) ---- */
        {
            long long vr = sys_call(9, 1, 0, 0, 0);   /* SYS_VMO_CREATE */
            if (vr == 0 || vr == -1) {
                sys_call(SYS_WRITE, DL_LOG_FD, (long long)(unsigned long long)"DL NO HANDOFF\n", 14, 0);
                goto out;
            }
            unsigned char *hv = (unsigned char *)(unsigned long long)vr;
            for (unsigned i = 0; i < arc_len; i++) hv[i] = arc[i];
            long long der = sys_call(SYS_CAP_GET, 12, 0, 0, 0);  /* dl→vf 端点 */
            if (der <= 0 || der == -1) {
                sys_call(SYS_WRITE, DL_LOG_FD, (long long)(unsigned long long)"DL NO VF EP\n", 12, 0);
                goto out;
            }
            unsigned int vf_ep = (unsigned int)(unsigned long long)der;
            /* 定位本 VMO 槽号: getaddr 扫描匹配基址 */
            unsigned slot = 0;
            for (int s = 0; s < 8; s++) {
                long long gr = sys_call(SYS_VMO_GETADDR, (long long)s, 0, 0, 0);
                if (gr != -1 && gr != 0 && (unsigned char *)(unsigned long long)gr == hv) {
                    slot = (unsigned)s;
                    break;
                }
            }
            memset(msg, 0, 48);
            msg[0] = 'P'; msg[1] = 'K'; msg[2] = 'G'; msg[3] = 'C';
            msg[4] = 1;                              /* op=DATA */
            msg[8] = (unsigned char)(slot & 0xFF);
            msg[9] = (unsigned char)((slot >> 8) & 0xFF);
            msg[10] = (unsigned char)((slot >> 16) & 0xFF);
            msg[11] = (unsigned char)((slot >> 24) & 0xFF);
            msg[12] = (unsigned char)(arc_len & 0xFF);
            msg[13] = (unsigned char)((arc_len >> 8) & 0xFF);
            msg[14] = (unsigned char)((arc_len >> 16) & 0xFF);
            msg[15] = (unsigned char)((arc_len >> 24) & 0xFF);
            for (int i = 0; i < 32; i++) msg[16 + i] = sha32[i];
            sock_send(vf_ep, msg, 48);
        }

        sys_call(SYS_WRITE, DL_LOG_FD, (long long)(unsigned long long)"DL READY\n", 9, 0);
    }

out:
    sys_call(SYS_EXIT, 0, 0, 0, 0);
    for (;;) { }
}
