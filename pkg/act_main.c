/* pkg/act_main.c — 包管理器激活进程 (Ring3, 规范 §3/§4.2)
 *
 * 规范 §3: 激活进程负责生成世代并切换。
 * 持有: 文件系统服务端点 (读写世代与视图映射), 与服务管理器的端点。
 *
 * 规范 §4.2:
 *   - 世代清单存 /mimicry/gen/<编号>
 *   - 当前世代编号记录在 /mimicry/gen/current
 *   - 切换: 先写新世代清单并 FSYNC, 再写 current (掉电安全)
 *   - 回滚: 切换到上一个世代清单, 不改目录
 *
 * 产物: 平坦二进制, 位置无关, 入口 act_main, 不依赖 .bss。
 */
#include <stdint.h>

#define SYS_WRITE      1
#define SYS_IPC_SEND   4
#define SYS_IPC_RECV_NB 29
#define SYS_SLEEP      14
#define SYS_BRK        15
#define SYS_CAP_GET    27
#define SYS_EXIT       60

#define ACT_LOG_FD    19   /* fd19 -> 行36 (专用行) */

/* [fix] 同 unpack_main.c: 用实测可用的 U6 快照演示通道 */
/* [89 轮] 包管理器链专用 MFS 客户端通道 (应答隔离, 见 unpack_main.c) */
#define MFSCLI_TOKEN  0x003FF014UL

/* MFS IPC op */
#define MFS_IPC_OPEN   0x01
#define MFS_IPC_WRITE  0x03
#define MFS_IPC_CLOSE  0x05
#define MFS_IPC_FSYNC  0x07
#define MFS_IPC_MKDIR  0x10

/* 世代路径 */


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

/* [debug] 事件轨迹: 0x21029C0 */
static volatile unsigned char * const ACT_TRACE = (volatile unsigned char *)0x21029C0;
static unsigned int act_trace_n = 1;
static void act_trace(unsigned char ev) {
    ACT_TRACE[act_trace_n & 0xFF] = ev;
    act_trace_n++;
}

static unsigned int read_mfs_tok(void) {
    volatile unsigned int *p = (volatile unsigned int *)(uintptr_t)MFSCLI_TOKEN;
    return *p;
}

static void mfs_req(unsigned char *req, unsigned int op, unsigned int fd,
                    unsigned int off, unsigned int len) {
    memset(req, 0, 48);
    req[0] = op & 0xFF; req[1] = (op >> 8) & 0xFF;
    req[2] = fd & 0xFF; req[3] = (fd >> 8) & 0xFF;
    req[4] = off & 0xFF; req[5] = (off >> 8) & 0xFF;
    req[6] = (off >> 16) & 0xFF; req[7] = (off >> 24) & 0xFF;
    req[8] = len & 0xFF; req[9] = (len >> 8) & 0xFF;
    req[10] = (len >> 16) & 0xFF; req[11] = (len >> 24) & 0xFF;
}

static int mfs_call(unsigned int tok, const unsigned char *req,
                    unsigned char *resp, unsigned long long *resp_len) {
    /* [fix] 发送重试: MFS 网关在途忙返回 -4 (立即失败), 调用方必须重试 */
    int sent = 0;
    for (int i = 0; i < 300 && !sent; i++) {
        long long sr = sys_call(SYS_IPC_SEND, (long long)tok,
                                (long long)(unsigned long long)req, 48, 0);
        if (sr == 0) { sent = 1; break; }
        sys_call(SYS_SLEEP, 0, 1, 0, 0);
    }
    if (!sent) return -1;
    /* [fix] 应答重试 (同 unpack_main.c): 等自己的应答到达 */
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
    return r == 0 ? 0 : -1;
}

/* MFS 收应答 (带重试): 应答比发送晚几拍, 单次 NB recv 会拿空 */
static int mfs_recv(unsigned int tok, unsigned char *resp,
                    unsigned long long *resp_len) {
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
        if (r == 0) return 0;
        sys_call(SYS_SLEEP, 0, 1, 0, 0);
    }
    return -1;
}

/* MKDIR (路径 inline, len 含 NUL; 已存在等错误忽略) */
static void mfs_mkdir(unsigned int tok, const char *path) {
    unsigned char req[48];
    unsigned char resp[48];
    unsigned long long rl = 0;
    unsigned int plen = 0;
    while (path[plen]) plen++;
    memset(req, 0, 48);
    req[0] = MFS_IPC_MKDIR & 0xFF; req[1] = (MFS_IPC_MKDIR >> 8) & 0xFF;
    req[8] = (unsigned char)((plen + 1) & 0xFF);
    for (unsigned int k = 0; k <= plen; k++) req[24 + k] = (unsigned char)path[k];
    sys_call(SYS_IPC_SEND, (long long)tok,
             (long long)(unsigned long long)req, 48, 0);
    mfs_recv(tok, resp, &rl);
}

/* OPEN 返回 fd, 失败返回负数 */
static int mfs_open(unsigned int tok, const char *path, unsigned int flags) {
    unsigned char req[48];
    unsigned char resp[48];
    unsigned long long rl = 0;
    unsigned int plen = 0;
    while (path[plen]) plen++;
    memset(req, 0, 48);
    req[0] = MFS_IPC_OPEN & 0xFF; req[1] = (MFS_IPC_OPEN >> 8) & 0xFF;
    req[8] = (unsigned char)((plen + 1) & 0xFF);
    req[12] = (unsigned char)(flags & 0xFF);
    for (unsigned int k = 0; k <= plen; k++) req[24 + k] = (unsigned char)path[k];
    sys_call(SYS_IPC_SEND, (long long)tok,
             (long long)(unsigned long long)req, 48, 0);
    if (mfs_recv(tok, resp, &rl) != 0) return -1;
    if (resp[0] != 0) return -2;   /* status */
    return (int)(resp[4] | (resp[5] << 8) | (resp[6] << 16) | (resp[7] << 24));
}

/* WRITE (inline ≤24B, 显式偏移, 规范 9 节) */
static int mfs_write(unsigned int tok, unsigned int fd,
                     unsigned int off, const char *data, unsigned int n) {
    unsigned char req[48];
    unsigned char resp[48];
    unsigned long long rl = 0;
    memset(req, 0, 48);
    req[0] = MFS_IPC_WRITE & 0xFF; req[1] = (MFS_IPC_WRITE >> 8) & 0xFF;
    req[2] = (unsigned char)(fd & 0xFF); req[3] = (unsigned char)((fd >> 8) & 0xFF);
    req[4] = (unsigned char)(off & 0xFF);
    req[5] = (unsigned char)((off >> 8) & 0xFF);
    req[8] = (unsigned char)(n & 0xFF);
    for (unsigned int k = 0; k < n; k++) req[24 + k] = (unsigned char)data[k];
    sys_call(SYS_IPC_SEND, (long long)tok,
             (long long)(unsigned long long)req, 48, 0);
    if (mfs_recv(tok, resp, &rl) != 0) return -1;
    return resp[0];
}

static void mfs_fsync(unsigned int tok) {
    unsigned char req[48];
    unsigned char resp[48];
    unsigned long long rl = 0;
    memset(req, 0, 48);
    req[0] = MFS_IPC_FSYNC & 0xFF;
    sys_call(SYS_IPC_SEND, (long long)tok,
             (long long)(unsigned long long)req, 48, 0);
    mfs_recv(tok, resp, &rl);
}

static void mfs_close(unsigned int tok, unsigned int fd) {
    unsigned char req[48];
    unsigned char resp[48];
    unsigned long long rl = 0;
    memset(req, 0, 48);
    req[0] = MFS_IPC_CLOSE & 0xFF; req[1] = (MFS_IPC_CLOSE >> 8) & 0xFF;
    req[2] = (unsigned char)(fd & 0xFF); req[3] = (unsigned char)((fd >> 8) & 0xFF);
    sys_call(SYS_IPC_SEND, (long long)tok,
             (long long)(unsigned long long)req, 48, 0);
    mfs_recv(tok, resp, &rl);
}

/* 激活 (规范 §4.2): MKDIR → 写新世代清单 → FSYNC → 写 current (最后写)。
 * [89 轮] GCC 构建 mfs.bin 的 MKDIR/路径类操作正常, 恢复规范布局。 */
static int activate(unsigned int tok) {
    mfs_mkdir(tok, "/mimicry");
    mfs_mkdir(tok, "/mimicry/gen");

    /* 1) 写新世代清单 (先写清单: store 路径 + 服务表) */
    static const char gen_body[] = "/mimicry/store/pkg.bin\n";
    int fd = mfs_open(tok, "/mimicry/gen/0001", 0x10 | 0x20 | 1);   /* O_CREAT|O_TRUNC|O_WRONLY */
    if (fd < 0) return -1;
    if (mfs_write(tok, (unsigned)fd, 0, gen_body,
                  sizeof(gen_body) - 1) != 0) return -2;
    mfs_fsync(tok);
    mfs_close(tok, (unsigned)fd);

    /* 2) 写 current 指向新世代 (规范 §4.2: 最后写, 掉电安全) */
    static const char cur_body[] = "0001\n";
    fd = mfs_open(tok, "/mimicry/gen/current", 0x10 | 0x20 | 1);
    if (fd < 0) return -3;
    if (mfs_write(tok, (unsigned)fd, 0, cur_body,
                  sizeof(cur_body) - 1) != 0) return -4;
    mfs_fsync(tok);
    mfs_close(tok, (unsigned)fd);
    return 0;
}

void act_main(void) {
    unsigned char *heap;
    unsigned char msg[64];
    unsigned long long len_out = 0;
    unsigned int mfs_tok;

    heap = (unsigned char *)sys_call(SYS_BRK, (long long)2048, 0, 0, 0);
    if ((long long)(unsigned long long)heap == (long long)-1) {
        sys_call(SYS_WRITE, ACT_LOG_FD, (long long)(unsigned long long)"ACT NO HEAP\n", 13, 0);
        goto out;
    }

    /* 等解包进程的 'PKGC' op=3 (STORED) 触发 (规范 §3 四进程链) */
    act_trace('W');
    {
        long long r = sys_call(SYS_CAP_GET, (long long)15, 0, 0, 0);
        if (r <= 0 || r == -1) {
            sys_call(SYS_WRITE, ACT_LOG_FD, (long long)(unsigned long long)"ACT NO EP\n", 10, 0);
            goto out;
        }
        unsigned int act_ep = (unsigned int)(unsigned long long)r;
        int ok = 0;
        for (int rounds = 0; rounds < 30000 && !ok; rounds++) {
            len_out = 0;
            if (mfs_recv(act_ep, msg, &len_out) == 0 && len_out >= 8
                && msg[0] == 'P' && msg[1] == 'K' && msg[2] == 'G' && msg[3] == 'C'
                && msg[4] == 3) {
                ok = 1;
                break;
            }
            sys_call(SYS_SLEEP, 0, 10, 0, 0);
        }
        if (!ok) {
            act_trace('T');   /* 触发超时 */
            sys_call(SYS_WRITE, ACT_LOG_FD, (long long)(unsigned long long)"ACT NO TRIGGER\n", 15, 0);
            goto out;
        }
    }

    mfs_tok = read_mfs_tok();
    if (mfs_tok == 0) {
        sys_call(SYS_WRITE, ACT_LOG_FD, (long long)(unsigned long long)"ACT NO MFS\n", 12, 0);
        goto out;
    }

    act_trace('G');
    {
        int r = activate(mfs_tok);
        act_trace(r == 0 ? 'O' : 'F');
        if (r == 0) {
            sys_call(SYS_WRITE, ACT_LOG_FD, (long long)(unsigned long long)"ACT GENERATION OK\n", 19, 0);
        } else {
            sys_call(SYS_WRITE, ACT_LOG_FD, (long long)(unsigned long long)"ACT GEN FAIL\n", 14, 0);
        }
    }

out:
    sys_call(SYS_EXIT, 0, 0, 0, 0);
    for (;;) { }
}
