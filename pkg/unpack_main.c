/* pkg/unpack_main.c — 包管理器解包进程 (Ring3, 规范 §3)
 *
 * 规范 §3: 解包进程是唯一有权写 store 的进程。
 * 持有: 文件系统服务端点 (写 store)。不持有网络端点。
 *
 * 流程: 读 MFS 客户端令牌 → OPEN store 文件 → 收验证进程传来的数据
 *       → WRITE 落盘 → CLOSE
 *
 * 产物: 平坦二进制, 位置无关, 入口 unpack_main, 不依赖 .bss。
 */
#include <stdint.h>

#define SYS_WRITE      1
#define SYS_IPC_SEND   4
#define SYS_IPC_RECV_NB 29
#define SYS_SLEEP      14
#define SYS_BRK        15
#define SYS_CAP_GET    27
#define SYS_EXIT       60

#define UNPACK_LOG_FD 18   /* fd18 -> 行35 (专用行) */

/* MFS 令牌页 (内核写)。
 * [fix] 0x3FF00C (shell 客户端通道) 的路径类操作在 guest 内一律 -22
 * (金丝雀: 无路径 CLOSE(fd=0) 也 -22, 宿主机 -9), 原因未明;
 * 0x3FF010 (userland6 快照演示通道) 实测可用 (SNAP 行 OK), 其演示
 * 已完成通道空闲, 改用之。 */
/* [89 轮] 包管理器链专用 MFS 客户端通道 (应答隔离, 见 unpack_main.c) */
#define MFSCLI_TOKEN  0x003FF014UL

/* MFS IPC op (mfs.h) */
#define MFS_IPC_OPEN   0x01
#define MFS_IPC_WRITE  0x03
#define MFS_IPC_CLOSE  0x05
#define MFS_IPC_FSYNC  0x07
#define MFS_IPC_MKDIR  0x10

/* vmo.asm: 10 = getaddr(槽号) → 64 位恒等基址 */
#define SYS_VMO_GETADDR 10

/* MFS 打开标志 */
#define MFS_O_WRONLY  1
#define MFS_O_CREAT   0x10
#define MFS_O_TRUNC   0x20

/* store 路径 */
#define STORE_PATH  "/mimicry/store/pkg.bin"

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

/* [debug] 事件轨迹: 0x21029A0 起顺序记录, 监控 xp 可读 */
static volatile unsigned char * const UP_TRACE = (volatile unsigned char *)0x21029A0;
static unsigned int up_trace_n = 1;
static void up_trace(unsigned char ev) {
    UP_TRACE[up_trace_n & 0xFF] = ev;
    up_trace_n++;
}

/* 读令牌页 (内核写, 恒等映射) */
static unsigned int read_mfs_tok(void) {
    volatile unsigned int *p = (volatile unsigned int *)(uintptr_t)MFSCLI_TOKEN;
    return *p;
}

/* MFS IPC 请求: 48B, op@0 fd@2 off@4 len@8 arg0@12 */
static void mfs_req(unsigned char *req, unsigned int op, unsigned int fd,
                    unsigned int off, unsigned int len, unsigned int arg0) {
    memset(req, 0, 48);
    req[0] = op & 0xFF; req[1] = (op >> 8) & 0xFF;
    req[2] = fd & 0xFF; req[3] = (fd >> 8) & 0xFF;
    req[4] = off & 0xFF; req[5] = (off >> 8) & 0xFF;
    req[6] = (off >> 16) & 0xFF; req[7] = (off >> 24) & 0xFF;
    req[8] = len & 0xFF; req[9] = (len >> 8) & 0xFF;
    req[10] = (len >> 16) & 0xFF; req[11] = (len >> 24) & 0xFF;
    req[12] = arg0 & 0xFF; req[13] = (arg0 >> 8) & 0xFF;
    req[14] = (arg0 >> 16) & 0xFF; req[15] = (arg0 >> 24) & 0xFF;
}

/* MFS IPC 应答: status@0 value@4 */
static int mfs_resp(const unsigned char *resp, unsigned int *value) {
    int status = resp[0] | (resp[1] << 8) | (resp[2] << 16) | (resp[3] << 24);
    *value = resp[4] | (resp[5] << 8) | (resp[6] << 16) | (resp[7] << 24);
    return status;
}

/* MFS 发送 + 收应答 */
static int mfs_call(unsigned int tok, const unsigned char *req, unsigned int req_len,
                    unsigned char *resp, unsigned long long *resp_len) {
    /* [fix] 发送重试: MFS 网关在途忙返回 -4 (立即失败), 调用方必须
     * 重试; 且只有发送成功后才收应答 (否则会拿旧缓冲误判)。 */
    int sent = 0;
    for (int i = 0; i < 300 && !sent; i++) {
        long long sr = sys_call(SYS_IPC_SEND, (long long)tok,
                                (long long)(unsigned long long)req,
                                (long long)req_len, 0);
        if (sr == 0) { sent = 1; up_trace('s'); break; }
        if (i == 0) up_trace((unsigned char)('0' + (-sr) % 10));  /* 首次失败码 */
        sys_call(SYS_SLEEP, 0, 1, 0, 0);
    }
    if (!sent) { up_trace('S'); return -1; }
    /* [fix] 应答重试: 应答比发送晚几拍, 单次 NB recv 会拿空甚至
     * 错位弹到上一条的应答。轮询等自己的应答 (在途串行化保证
     * FIFO 顺序 = 请求顺序)。 */
    unsigned int cap_out = 0;
    long long r = -1;
    for (int i = 0; i < 300; i++) {
        register long long cap_ptr __asm__("r8") = (long long)(unsigned long long)&cap_out;
        __asm__ volatile ("int $0x80"
            : "=a"(r)
            : "a"((long long)SYS_IPC_RECV_NB), "D"((long long)tok),
              "S"((long long)(unsigned long long)resp),
              "d"((long long)(unsigned long long)resp_len),
              "r"(cap_ptr)
            : "%rcx", "%r11", "memory");
        if (r == 0) break;
        sys_call(SYS_SLEEP, 0, 1, 0, 0);
    }
    if (r != 0) { up_trace('R'); return -1; }
    up_trace('r');
    /* [debug] 应答 status 全 32 位 (8 个 hex) */
    {
        unsigned int st = (unsigned int)resp[0] | ((unsigned int)resp[1] << 8)
                        | ((unsigned int)resp[2] << 16) | ((unsigned int)resp[3] << 24);
        for (int k = 7; k >= 0; k--)
            up_trace("0123456789ABCDEF"[(st >> (k * 4)) & 0xF]);
    }
    return 0;
}

/* 单次 NB recv (金丝雀排空用) */
static int mfs_recv_once(unsigned int tok, unsigned char *resp,
                         unsigned long long *resp_len) {
    unsigned int cap_out = 0;
    long long r;
    register long long cap_ptr __asm__("r8") = (long long)(unsigned long long)&cap_out;
    __asm__ volatile ("int $0x80"
        : "=a"(r)
        : "a"((long long)SYS_IPC_RECV_NB), "D"((long long)tok),
          "S"((long long)(unsigned long long)resp),
          "d"((long long)(unsigned long long)resp_len),
          "r"(cap_ptr)
        : "%rcx", "%r11", "memory");
    return (int)r;
}

/* status 8 个 hex nibble 入轨迹 */
static void trace_status(unsigned char *resp) {
    unsigned int st = (unsigned int)resp[0] | ((unsigned int)resp[1] << 8)
                    | ((unsigned int)resp[2] << 16) | ((unsigned int)resp[3] << 24);
    for (int k = 7; k >= 0; k--)
        up_trace("0123456789ABCDEF"[(st >> (k * 4)) & 0xF]);
}

/* 收验证进程的数据 (端点 role 13) */
static int vf_recv(unsigned int ep, unsigned char *buf, unsigned long long *len_out) {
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

void unpack_main(void) {
    unsigned char *heap;
    unsigned char req[48];
    unsigned char resp[48];
    unsigned char data[256];
    unsigned long long len_out = 0;
    unsigned int mfs_tok;
    unsigned int total = 0;
    unsigned int slot = 0, dlen = 0;
    int rounds = 0;

    /* 堆 (规范 §10) */
    heap = (unsigned char *)sys_call(SYS_BRK, (long long)4096, 0, 0, 0);
    if ((long long)(unsigned long long)heap == (long long)-1) {
        sys_call(SYS_WRITE, UNPACK_LOG_FD, (long long)(unsigned long long)"UP NO HEAP\n", 12, 0);
        goto out;
    }

    /* [89 轮] FS 就绪门控 (规范 init §4 硬顺序的客户端侧等价):
     * mfs.bin 自检+格式化需 20s+, 慢主机更久; 在 FS 挂载完成前
     * 一切 MFS 请求都会 -EINVAL。轮询 SNAP_LIST (快照演示同款 op,
     * 已验证可用) 直到 status >= 0 (挂载完成, 空列表) 或出现其他
     * 确定应答, 预算 60s。 */
    {
        unsigned int fs_tok = *(volatile unsigned int *)0x003FF010UL;
        int ready = 0;
        up_trace('F');   /* FS 就绪等待开始 */
        if (fs_tok != 0) {
            memset(req, 0, 48);
            req[0] = 0x23;   /* MFS_IPC_SNAP_LIST */
            for (int i = 0; i < 60000 && !ready; i++) {  /* 600s: 慢主机(锁屏降频)容忍 */
                if (sys_call(SYS_IPC_SEND, (long long)fs_tok,
                             (long long)(unsigned long long)req, 48, 0) == 0) {
                    for (int j = 0; j < 100; j++) {
                        len_out = 0;
                        if (mfs_recv_once(fs_tok, resp, &len_out) == 0) {
                            unsigned int st = (unsigned int)resp[0]
                                | ((unsigned int)resp[1] << 8)
                                | ((unsigned int)resp[2] << 16)
                                | ((unsigned int)resp[3] << 24);
                            /* -22 = 未挂载/未就绪, 继续等; 其余视为就绪 */
                            if (st != 0xFFFFFFEAu) { ready = 1; }
                            break;
                        }
                        sys_call(SYS_SLEEP, 0, 1, 0, 0);
                    }
                } else {
                    sys_call(SYS_SLEEP, 0, 5, 0, 0);
                }
                if (!ready) sys_call(SYS_SLEEP, 0, 5, 0, 0);
            }
            up_trace(ready ? 'R' : 'T'); up_trace('|');
        }
    }

    /* [隔离实验 88→89] 启动即发 CLOSE(fd=0) 金丝雀走 shell 通道
     * (0x3FF00C, boot 期无任何其他 MFS 流量):
     *   -9  → guest MFS IPC 本身正常, 之前 -22 为后续干扰所致
     *   -22 → guest MFS IPC 对新客户端本质损坏 (与时间/干扰无关) */
    {
        unsigned int canary_tok = *(volatile unsigned int *)0x003FF00CUL;
        up_trace('C');
        if (canary_tok != 0) {
            memset(req, 0, 48);
            req[0] = MFS_IPC_CLOSE & 0xFF; req[1] = (MFS_IPC_CLOSE >> 8) & 0xFF;
            int sent = 0;
            for (int i = 0; i < 300 && !sent; i++) {
                if (sys_call(SYS_IPC_SEND, (long long)canary_tok,
                             (long long)(unsigned long long)req, 48, 0) == 0)
                    sent = 1;
                else sys_call(SYS_SLEEP, 0, 1, 0, 0);
            }
            up_trace(sent ? 's' : 'S');
            if (sent) {
                /* 服务循环在自检(格式化 20s+)后才就绪, 窗口放宽到 60s */
                for (int i = 0; i < 6000; i++) {
                    len_out = 0;
                    if (mfs_recv_once(canary_tok, resp, &len_out) == 0) {
                        trace_status(resp);
                        break;
                    }
                    sys_call(SYS_SLEEP, 0, 1, 0, 0);
                }
            }
            up_trace('|');
        } else {
            up_trace('N'); up_trace('|');
        }
    }

    /* 收验证进程控制消息 (规范 §3: 数据经 VMO, 控制经 IPC) */
    {
        long long r = sys_call(SYS_CAP_GET, (long long)13, 0, 0, 0);
        if (r <= 0 || r == (long long)-1) {
            sys_call(SYS_WRITE, UNPACK_LOG_FD, (long long)(unsigned long long)"UP NO EP\n", 9, 0);
            goto out;
        }
        unsigned int vf_ep = (unsigned int)(unsigned long long)r;

        int ok = 0;
        up_trace('W');   /* 等待中 */
        while (rounds < 30000 && !ok) {
            len_out = 0;
            if (vf_recv(vf_ep, req, &len_out) == 0 && len_out >= 48
                && req[0] == 'P' && req[1] == 'K' && req[2] == 'G' && req[3] == 'C'
                && req[4] == 2) {
                slot = (unsigned int)req[8] | ((unsigned int)req[9] << 8)
                     | ((unsigned int)req[10] << 16) | ((unsigned int)req[11] << 24);
                dlen = (unsigned int)req[12] | ((unsigned int)req[13] << 8)
                     | ((unsigned int)req[14] << 16) | ((unsigned int)req[15] << 24);
                ok = 1;
                break;
            }
            sys_call(SYS_SLEEP, 0, 10, 0, 0);
            rounds++;
        }
        if (!ok) {
            sys_call(SYS_WRITE, UNPACK_LOG_FD, (long long)(unsigned long long)"UP NO DATA\n", 12, 0);
            goto out;
        }
        if (slot >= 8 || dlen == 0 || dlen > 256) {
            sys_call(SYS_WRITE, UNPACK_LOG_FD, (long long)(unsigned long long)"UP BAD MSG\n", 11, 0);
            goto out;
        }
        {
            long long gr = sys_call(SYS_VMO_GETADDR, (long long)slot, 0, 0, 0);
            if (gr == -1 || gr == 0) {
                sys_call(SYS_WRITE, UNPACK_LOG_FD, (long long)(unsigned long long)"UP NO VMO\n", 10, 0);
                goto out;
            }
            unsigned char *vb = (unsigned char *)(unsigned long long)gr;
            for (unsigned int i = 0; i < dlen; i++) data[i] = vb[i];
            up_trace('V');   /* VMO 数据已读 */
        }
    }

    /* 写 store (规范 §4.1: 只有解包进程可以写 store) */
    mfs_tok = read_mfs_tok();
    up_trace('T');   /* 拿到 MFS 令牌 */
    /* [debug] 令牌值 4 字节入轨迹 */
    up_trace((unsigned char)(mfs_tok & 0xFF));
    up_trace((unsigned char)((mfs_tok >> 8) & 0xFF));
    up_trace((unsigned char)((mfs_tok >> 16) & 0xFF));
    up_trace((unsigned char)((mfs_tok >> 24) & 0xFF));
    if (mfs_tok == 0) {
        sys_call(SYS_WRITE, UNPACK_LOG_FD, (long long)(unsigned long long)"UP NO MFS\n", 10, 0);
        goto out;
    }
    {
        /* 建目录 (规范 §4.1: /mimicry/store); 已存在则忽略。
         * [fix 89 轮] GCC 构建 mfs.bin 的 MKDIR/路径类操作正常
         * (MSVC 产物行为差异已坐实, 见 SPEC-AUDIT.md)。 */
        {
            static const char dirs[3][16] = { "/mimicry", "/mimicry/store", "/mimicry/gen" };
            for (int i = 0; i < 3; i++) {
                unsigned int dl = 0;
                const char *d = dirs[i];
                while (d[dl]) dl++;
                memset(req, 0, 48);
                req[0] = MFS_IPC_MKDIR & 0xFF; req[1] = (MFS_IPC_MKDIR >> 8) & 0xFF;
                req[8] = (unsigned char)((dl + 1) & 0xFF);
                for (unsigned int k = 0; k <= dl; k++) req[24 + k] = (unsigned char)d[k];
                if (mfs_call(mfs_tok, req, 48, resp, &len_out) == 0) {
                    /* [debug] MKDIR 应答 status 低 2 字节入轨迹 */
                    unsigned int st = (unsigned int)resp[0] | ((unsigned int)resp[1] << 8);
                    up_trace("0123456789ABCDEF"[(st >> 12) & 0xF]);
                    up_trace("0123456789ABCDEF"[(st >> 8) & 0xF]);
                    up_trace("0123456789ABCDEF"[(st >> 4) & 0xF]);
                    up_trace("0123456789ABCDEF"[st & 0xF]);
                } else {
                    up_trace('m'); up_trace('m');
                }
            }
            up_trace('K');
        }

        up_trace('K');   /* MKDIR 完成 */
        /* [金丝雀 v2] CLOSE(0x05, fd=0): 无路径操作, 宿主机语义 = -9 EBADF。
         * 先排空通道记录陈旧应答, 再发送, 发送后持续排空 2s 记录所有应答。 */
        {
            int stale = 0;
            for (int i = 0; i < 50; i++) {
                len_out = 0;
                if (mfs_recv_once(mfs_tok, resp, &len_out) != 0) break;
                stale++;
                trace_status(resp);
                up_trace('|');
            }
            up_trace('D'); up_trace('|');   /* 排空完成, stale 计数后续无 */
            memset(req, 0, 48);
            req[0] = MFS_IPC_CLOSE & 0xFF; req[1] = (MFS_IPC_CLOSE >> 8) & 0xFF;
            int sent = 0;
            for (int i = 0; i < 300 && !sent; i++) {
                if (sys_call(SYS_IPC_SEND, (long long)mfs_tok,
                             (long long)(unsigned long long)req, 48, 0) == 0)
                    sent = 1;
                else sys_call(SYS_SLEEP, 0, 1, 0, 0);
            }
            up_trace(sent ? 's' : 'S'); up_trace('|');
            if (sent) {
                int got = 0;
                for (int i = 0; i < 200; i++) {
                    len_out = 0;
                    if (mfs_recv_once(mfs_tok, resp, &len_out) == 0) {
                        got++;
                        trace_status(resp);
                        up_trace('|');
                        if (got >= 1) break;
                    }
                    sys_call(SYS_SLEEP, 0, 1, 0, 0);
                }
                up_trace('E'); up_trace('|');
                /* [判别] SNAP_LIST(0x23): 快照演示同款 op (无路径无fd),
                 * userland6 走同通道实测可用。若此 op 从 unpack 也成功
                 * (status>=-2) → 客户端/通道无罪, 失败锁定在 0x01-0x14
                 * 路径/fd 类 op 的处理。 */
                memset(req, 0, 48);
                req[0] = 0x23;   /* MFS_IPC_SNAP_LIST */
                sent = 0;
                for (int i = 0; i < 300 && !sent; i++) {
                    if (sys_call(SYS_IPC_SEND, (long long)mfs_tok,
                                 (long long)(unsigned long long)req, 48, 0) == 0)
                        sent = 1;
                    else sys_call(SYS_SLEEP, 0, 1, 0, 0);
                }
                up_trace(sent ? 's' : 'S'); up_trace('|');
                if (sent) {
                    for (int i = 0; i < 200; i++) {
                        len_out = 0;
                        if (mfs_recv_once(mfs_tok, resp, &len_out) == 0) {
                            trace_status(resp);
                            up_trace('|');
                            break;
                        }
                        sys_call(SYS_SLEEP, 0, 1, 0, 0);
                    }
                    up_trace('E'); up_trace('|');
                }
            }
        }
        /* OPEN store 文件 (O_CREAT|O_TRUNC|O_WRONLY) */
        unsigned int plen = 0;
        while (STORE_PATH[plen]) plen++;
        memset(req, 0, 48);
        req[0] = MFS_IPC_OPEN & 0xFF; req[1] = (MFS_IPC_OPEN >> 8) & 0xFF;
        req[8] = (unsigned char)((plen + 1) & 0xFF);
        req[12] = 0x31;   /* arg0 = O_CREAT|O_TRUNC|O_WRONLY */
        for (unsigned int k = 0; k <= plen; k++) req[24 + k] = (unsigned char)STORE_PATH[k];
        if (mfs_call(mfs_tok, req, 48, resp, &len_out) != 0) {
            sys_call(SYS_WRITE, UNPACK_LOG_FD, (long long)(unsigned long long)"UP OPEN ERR\n", 12, 0);
            goto out;
        }
        {
            unsigned int value = 0;
            int st = mfs_resp(resp, &value);
            if (st != 0) {
                /* [debug] OPEN 失败: status 低 16 位上屏 */
                char msg[24];
                msg[0] = 'U'; msg[1] = 'P'; msg[2] = ' '; msg[3] = 'O'; msg[4] = 'P';
                msg[5] = ' '; msg[6] = 'E'; msg[7] = 'N'; msg[8] = ' ';
                msg[9] = "0123456789ABCDEF"[(st >> 12) & 0xF];
                msg[10] = "0123456789ABCDEF"[(st >> 8) & 0xF];
                msg[11] = "0123456789ABCDEF"[(st >> 4) & 0xF];
                msg[12] = "0123456789ABCDEF"[st & 0xF];
                msg[13] = '\n';
                sys_call(SYS_WRITE, UNPACK_LOG_FD, (long long)(unsigned long long)msg, 14, 0);
                goto out;
            }
            /* WRITE 分片 (inline ≤24B, 显式偏移, 规范 9 节) */
            unsigned int off = 0;
            int werr = 0;
            while (off < dlen && !werr) {
                unsigned int n = dlen - off;
                if (n > 24) n = 24;
                memset(req, 0, 48);
                req[0] = MFS_IPC_WRITE & 0xFF; req[1] = (MFS_IPC_WRITE >> 8) & 0xFF;
                req[2] = 0; req[3] = 0;   /* fd = 0 */
                req[4] = (unsigned char)(off & 0xFF);
                req[5] = (unsigned char)((off >> 8) & 0xFF);
                req[8] = (unsigned char)(n & 0xFF);
                for (unsigned int k = 0; k < n; k++) req[24 + k] = data[off + k];
                if (mfs_call(mfs_tok, req, 48, resp, &len_out) != 0) { werr = 1; break; }
                unsigned int value2 = 0;
                if (mfs_resp(resp, &value2) != 0) { werr = 1; break; }
                total += value2;
                off += n;
            }
            up_trace('W');   /* WRITE 完成 */
            /* FSYNC + CLOSE */
            memset(req, 0, 48);
            req[0] = MFS_IPC_FSYNC & 0xFF;
            mfs_call(mfs_tok, req, 48, resp, &len_out);
            memset(req, 0, 48);
            req[0] = MFS_IPC_CLOSE & 0xFF;
            mfs_call(mfs_tok, req, 48, resp, &len_out);
            if (werr || total != dlen) {
                char msg[24];
                msg[0] = 'U'; msg[1] = 'P'; msg[2] = ' '; msg[3] = 'W'; msg[4] = 'R';
                msg[5] = ' '; msg[6] = 'F'; msg[7] = ' '; msg[8] = 't'; msg[9] = '=';
                unsigned int v = total; int p = 10;
                if (v == 0) msg[p++] = '0';
                else { char dg[10]; int dn = 0; while (v) { dg[dn++] = (char)('0' + v % 10); v /= 10; } while (dn) msg[p++] = dg[--dn]; }
                msg[p++] = '\n';
                sys_call(SYS_WRITE, UNPACK_LOG_FD, (long long)(unsigned long long)msg, (long long)p, 0);
                goto out;
            }
        }
    }

    /* 通知激活进程 (规范 §3: 解包→激活 控制链) */
    up_trace('D');   /* store 写完 */
    {
        long long ar = sys_call(SYS_CAP_GET, (long long)15, 0, 0, 0);
        if (ar <= 0 || ar == -1) {
            sys_call(SYS_WRITE, UNPACK_LOG_FD, (long long)(unsigned long long)"UP NO ACT EP\n", 13, 0);
            goto out;
        }
        unsigned int act_ep = (unsigned int)(unsigned long long)ar;
        memset(req, 0, 48);
        req[0] = 'P'; req[1] = 'K'; req[2] = 'G'; req[3] = 'C';
        req[4] = 3;   /* op=STORED */
        req[12] = (unsigned char)(total & 0xFF);
        req[13] = (unsigned char)((total >> 8) & 0xFF);
        sys_call(SYS_IPC_SEND, (long long)act_ep,
                 (long long)(unsigned long long)req, 48, 0);
    }

    /* 报告 */
    {
        char msg2[24];
        msg2[0] = 'U'; msg2[1] = 'P'; msg2[2] = ' ';
        msg2[3] = 'O'; msg2[4] = 'K'; msg2[5] = ' ';
        unsigned int v = total;
        int p = 6;
        char digits[10];
        int dn = 0;
        if (v == 0) digits[dn++] = '0';
        while (v > 0) { digits[dn++] = (char)('0' + (v % 10)); v /= 10; }
        while (dn > 0) msg2[p++] = digits[--dn];
        msg2[p++] = '\n';
        sys_call(SYS_WRITE, UNPACK_LOG_FD, (long long)(unsigned long long)msg2, (long long)p, 0);
    }

out:
    sys_call(SYS_EXIT, 0, 0, 0, 0);
    for (;;) { }
}
