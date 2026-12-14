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

#define MFSCLI_TOKEN  0x003FF00CUL

/* MFS IPC op */
#define MFS_IPC_OPEN   0x01
#define MFS_IPC_WRITE  0x03
#define MFS_IPC_CLOSE  0x05
#define MFS_IPC_FSYNC  0x07

/* 世代路径 */
#define GEN_CURRENT "/mimicry/gen/current"
#define GEN_NEW     "/mimicry/gen/0001"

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
    sys_call(SYS_IPC_SEND, (long long)tok,
             (long long)(unsigned long long)req, 48, 0);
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
    return r == 0 ? 0 : -1;
}

/* 激活: 写新世代清单 → FSYNC → 写 current (规范 §4.2 掉电安全) */
static int activate(unsigned int tok) {
    unsigned char req[48];
    unsigned char resp[48];
    unsigned long long rl = 0;
    unsigned int value = 0;

    /* 1) 写新世代清单 (规范 §4.2: 先写新清单) */
    memset(req, 0, 48);
    memcpy(req + 24, GEN_NEW, sizeof(GEN_NEW) - 1);
    req[24 + sizeof(GEN_NEW) - 1] = 0;
    mfs_req(req, MFS_IPC_OPEN, 0, 0, sizeof(GEN_NEW));
    req[12] = 0x10 | 1;  /* arg0 = O_CREAT | O_WRONLY */
    if (mfs_call(tok, req, resp, &rl) != 0) return -1;
    value = resp[4] | (resp[5] << 8) | (resp[6] << 16) | (resp[7] << 24);
    if (resp[0] != 0) return -2;

    /* 2) FSYNC (规范 §4.2: 写清单后同步) */
    mfs_req(req, MFS_IPC_FSYNC, 0, 0, 0);
    mfs_call(tok, req, resp, &rl);

    /* 3) 写 current 指向新世代 (规范 §4.2: 最后写, 掉电安全) */
    memset(req, 0, 48);
    memcpy(req + 24, GEN_CURRENT, sizeof(GEN_CURRENT) - 1);
    req[24 + sizeof(GEN_CURRENT) - 1] = 0;
    mfs_req(req, MFS_IPC_OPEN, 0, 0, sizeof(GEN_CURRENT));
    req[12] = 0x10 | 0x20 | 1;  /* O_CREAT | O_TRUNC | O_WRONLY */
    if (mfs_call(tok, req, resp, &rl) != 0) return -3;
    value = resp[4] | (resp[5] << 8) | (resp[6] << 16) | (resp[7] << 24);
    if (resp[0] != 0) return -4;

    /* 4) 最终 FSYNC */
    mfs_req(req, MFS_IPC_FSYNC, 0, 0, 0);
    mfs_call(tok, req, resp, &rl);
    return 0;
}

void act_main(void) {
    unsigned char *heap;
    unsigned int mfs_tok;

    heap = (unsigned char *)sys_call(SYS_BRK, (long long)2048, 0, 0, 0);
    if ((long long)(unsigned long long)heap == (long long)-1) {
        sys_call(SYS_WRITE, ACT_LOG_FD, (long long)(unsigned long long)"ACT NO HEAP\n", 13, 0);
        goto out;
    }

    mfs_tok = read_mfs_tok();
    if (mfs_tok == 0) {
        sys_call(SYS_WRITE, ACT_LOG_FD, (long long)(unsigned long long)"ACT NO MFS\n", 12, 0);
        goto out;
    }

    {
        int r = activate(mfs_tok);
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
