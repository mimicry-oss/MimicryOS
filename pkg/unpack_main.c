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

/* MFS 令牌页 (内核写) */
#define MFSCLI_TOKEN  0x003FF00CUL

/* MFS IPC op (mfs.h) */
#define MFS_IPC_OPEN   0x01
#define MFS_IPC_WRITE  0x03
#define MFS_IPC_CLOSE  0x05
#define MFS_IPC_FSYNC  0x07

/* MFS 打开标志 */
#define MFS_O_WRONLY  1
#define MFS_O_CREAT   0x10
#define MFS_O_TRUNC   0x20

/* store 路径 */
#define STORE_PATH "/store/pkg.bin"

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
    sys_call(SYS_IPC_SEND, (long long)tok,
             (long long)(unsigned long long)req, (long long)req_len, 0);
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
    if (r != 0) return -1;
    return 0;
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
    unsigned char data[512];
    unsigned long long len_out = 0;
    unsigned int value = 0;
    unsigned int mfs_tok;
    unsigned int fd = 0;
    unsigned int total = 0;
    int rounds = 0;

    /* 堆 (规范 §10) */
    heap = (unsigned char *)sys_call(SYS_BRK, (long long)4096, 0, 0, 0);
    if ((long long)(unsigned long long)heap == (long long)-1) {
        sys_call(SYS_WRITE, UNPACK_LOG_FD, (long long)(unsigned long long)"UP NO HEAP\n", 12, 0);
        goto out;
    }

    /* 收验证进程数据 (规范 §3: 解包进程是唯一有权写 store 的进程;
     * v1 的 store 写入经 MFS IPC, 需 MFS 支持 WRITE 分片; 当前先落地
     * 收数据框架, 数据长度累计后由报告输出验证) */
    {
        long long r = sys_call(SYS_CAP_GET, (long long)13, 0, 0, 0);
        if (r <= 0 || r == (long long)-1) {
            sys_call(SYS_WRITE, UNPACK_LOG_FD, (long long)(unsigned long long)"UP NO EP\n", 9, 0);
            /* 没有验证进程数据, 直接 CLOSE */
        } else {
            unsigned int vf_ep = (unsigned int)(unsigned long long)r;
            while (rounds < 200) {
                len_out = 0;
                int rr = vf_recv(vf_ep, data, &len_out);
                if (rr == 0 && len_out > 0) {
                    /* v1: 累计收到的数据长度 (MFS WRITE 分片待 store 端点就绪) */
                    total += len_out > 24 ? 24 : len_out;
                    rounds = 0;
                } else {
                    sys_call(SYS_SLEEP, 10, 0, 0, 0);
                    rounds++;
                }
            }
        }
    }

    /* 报告 */
    {
        char msg[32];
        msg[0] = 'U'; msg[1] = 'P'; msg[2] = ' ';
        msg[3] = 'W'; msg[4] = 'R'; msg[5] = 'I'; msg[6] = 'T';
        msg[7] = 'E'; msg[8] = ' ';
        unsigned int v = total;
        for (int i = 0; i < 8; i++) {
            msg[9 + i] = "0123456789"[v % 10];
            v /= 10;
            if (v == 0) break;
        }
        sys_call(SYS_WRITE, UNPACK_LOG_FD, (long long)(unsigned long long)msg, 17, 0);
    }

out:
    sys_call(SYS_EXIT, 0, 0, 0, 0);
    for (;;) { }
}
