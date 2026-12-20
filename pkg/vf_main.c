/* pkg/vf_main.c — 包管理器验证进程 (Ring3, 规范 §3)
 *
 * 规范 §3: 验证进程只负责校验签名与哈希。
 * 持有: 只持有收发数据的端点。不持有网络端点和文件系统端点。
 *
 * 流程: 收下载进程传来的数据 → 算 SHA-256 → 与清单哈希比对 → 报告结果
 *
 * 产物: 平坦二进制, 位置无关, 入口 vf_main, 不依赖 .bss。
 */
#include <stdint.h>

#define SYS_WRITE      1
#define SYS_IPC_SEND   4
#define SYS_IPC_RECV_NB 29
#define SYS_SLEEP      14
#define SYS_BRK        15
#define SYS_CAP_GET    27
#define SYS_EXIT       60

/* vmo.asm: 10 = getaddr(槽号) → 64 位恒等基址 */
#define SYS_VMO_GETADDR 10

#define VF_LOG_FD     17   /* fd17 -> 行34 (专用行) */

/* SHA-256 常量 (规范 §3: 校验哈希) */
static const uint32_t K256[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,
    0x923f82a4,0xab1c5ed5,0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,
    0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,0xe49b69c1,0xefbe4786,
    0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,
    0x06ca6351,0x14292967,0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,
    0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,0xa2bfe8a1,0xa81a664b,
    0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,
    0x5b9cca4f,0x682e6ff3,0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,
    0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
};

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

/* ---- SHA-256 (RFC 6234 精简实现) ---- */
typedef struct { uint32_t h[8]; uint64_t len; uint8_t buf[64]; uint32_t buflen; } sha256_ctx;

static uint32_t rotr(uint32_t x, uint32_t n) { return (x >> n) | (x << (32 - n)); }

static void sha256_transform(sha256_ctx *c, const uint8_t *p) {
    uint32_t w[64], a, b, cc, d, e, f, g, h, t1, t2;
    int i;
    for (i = 0; i < 16; i++) {
        w[i] = ((uint32_t)p[i*4] << 24) | ((uint32_t)p[i*4+1] << 16)
             | ((uint32_t)p[i*4+2] << 8) | (uint32_t)p[i*4+3];
    }
    for (i = 16; i < 64; i++) {
        uint32_t s0 = rotr(w[i-15], 7) ^ rotr(w[i-15], 18) ^ (w[i-15] >> 3);
        uint32_t s1 = rotr(w[i-2], 17) ^ rotr(w[i-2], 19) ^ (w[i-2] >> 10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    a = c->h[0]; b = c->h[1]; cc = c->h[2]; d = c->h[3];
    e = c->h[4]; f = c->h[5]; g = c->h[6]; h = c->h[7];
    for (i = 0; i < 64; i++) {
        uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        t1 = h + S1 + ch + K256[i] + w[i];
        uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
        uint32_t maj = (a & b) ^ (a & cc) ^ (b & cc);
        t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = cc; cc = b; b = a; a = t1 + t2;
    }
    c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d;
    c->h[4] += e; c->h[5] += f; c->h[6] += g; c->h[7] += h;
}

static void sha256_init(sha256_ctx *c) {
    c->h[0]=0x6a09e667; c->h[1]=0xbb67ae85; c->h[2]=0x3c6ef372;
    c->h[3]=0xa54ff53a; c->h[4]=0x510e527f; c->h[5]=0x9b05688c;
    c->h[6]=0x1f83d9ab; c->h[7]=0x5be0cd19;
    c->len = 0; c->buflen = 0;
}

static void sha256_update(sha256_ctx *c, const uint8_t *data, uint32_t len) {
    uint32_t i = 0;
    c->len += (uint64_t)len;
    while (i < len) {
        c->buf[c->buflen++] = data[i++];
        if (c->buflen == 64) {
            sha256_transform(c, c->buf);
            c->buflen = 0;
        }
    }
}

static void sha256_final(sha256_ctx *c, uint8_t out[32]) {
    uint64_t bits = c->len * 8;
    uint32_t i = c->buflen;
    c->buf[i++] = 0x80;
    if (i > 56) {
        while (i < 64) c->buf[i++] = 0;
        sha256_transform(c, c->buf);
        i = 0;
    }
    while (i < 56) c->buf[i++] = 0;
    for (int j = 0; j < 8; j++) c->buf[56+j] = (uint8_t)(bits >> (56 - 8*j));
    sha256_transform(c, c->buf);
    for (int j = 0; j < 8; j++) {
        out[j*4]   = (uint8_t)(c->h[j] >> 24);
        out[j*4+1] = (uint8_t)(c->h[j] >> 16);
        out[j*4+2] = (uint8_t)(c->h[j] >> 8);
        out[j*4+3] = (uint8_t)(c->h[j]);
    }
}

/* 收端点消息 (非阻塞) */
static int ep_recv(unsigned int ep, unsigned char *buf, unsigned long long *len_out) {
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

/* 发端点消息 */
static int ep_send(unsigned int ep, const unsigned char *buf, unsigned int len) {
    long long r = sys_call(SYS_IPC_SEND, (long long)ep,
                          (long long)(unsigned long long)buf, (long long)len, 0);
    return (int)r;
}

void vf_main(void) {
    unsigned char *heap;
    unsigned char msg[64];
    unsigned long long len_out;

    /* 堆 (规范 §10) */
    heap = (unsigned char *)sys_call(SYS_BRK, (long long)4096, 0, 0, 0);
    if ((long long)(unsigned long long)heap == (long long)-1) {
        sys_call(SYS_WRITE, VF_LOG_FD, (long long)(unsigned long long)"VF NO HEAP\n", 12, 0);
        goto out;
    }
    unsigned char *data = heap;            /* 归档净荷 (从 VMO 读出) */

    /* 收下载进程的控制消息 (规范 §3: 数据经 VMO, 控制经 IPC) */
    {
        long long r = sys_call(SYS_CAP_GET, (long long)12, 0, 0, 0);
        if (r <= 0 || r == (long long)-1) {
            sys_call(SYS_WRITE, VF_LOG_FD, (long long)(unsigned long long)"VF NO EP\n", 9, 0);
            goto out;
        }
        unsigned int dl_ep = (unsigned int)(unsigned long long)r;

        /* 等 'PKGC' op=1 (DATA): slot@8 len@12 sha32@16 */
        int ok = 0;
        unsigned int slot = 0, dlen = 0;
        unsigned char want[32];
        for (int rounds = 0; rounds < 30000 && !ok; rounds++) {
            len_out = 0;
            if (ep_recv(dl_ep, msg, &len_out) == 0 && len_out >= 48
                && msg[0] == 'P' && msg[1] == 'K' && msg[2] == 'G' && msg[3] == 'C'
                && msg[4] == 1) {
                slot = (unsigned int)msg[8] | ((unsigned int)msg[9] << 8)
                     | ((unsigned int)msg[10] << 16) | ((unsigned int)msg[11] << 24);
                dlen = (unsigned int)msg[12] | ((unsigned int)msg[13] << 8)
                     | ((unsigned int)msg[14] << 16) | ((unsigned int)msg[15] << 24);
                for (int i = 0; i < 32; i++) want[i] = msg[16 + i];
                ok = 1;
                break;
            }
            sys_call(SYS_SLEEP, 0, 10, 0, 0);
        }
        if (!ok) {
            sys_call(SYS_WRITE, VF_LOG_FD, (long long)(unsigned long long)"VF NO DATA\n", 12, 0);
            goto out;
        }

        /* 从 VMO 读归档 (vmo.asm: 10 = getaddr(slot) → 64 位基址) */
        if (slot >= 8 || dlen == 0 || dlen > 8192) {
            sys_call(SYS_WRITE, VF_LOG_FD, (long long)(unsigned long long)"VF BAD MSG\n", 11, 0);
            goto out;
        }
        {
            long long gr = sys_call(SYS_VMO_GETADDR, (long long)slot, 0, 0, 0);
            if (gr == -1 || gr == 0) {
                sys_call(SYS_WRITE, VF_LOG_FD, (long long)(unsigned long long)"VF NO VMO\n", 10, 0);
                goto out;
            }
            unsigned char *vb = (unsigned char *)(unsigned long long)gr;
            for (unsigned int i = 0; i < dlen; i++) data[i] = vb[i];
        }

        /* SHA-256 并与清单哈希比对 (规范 §3/§8: 任一校验失败必须中止) */
        sha256_ctx ctx;
        unsigned char digest[32];
        sha256_init(&ctx);
        sha256_update(&ctx, data, dlen);
        sha256_final(&ctx, digest);
        int match = 1;
        for (int i = 0; i < 32; i++) if (digest[i] != want[i]) { match = 0; break; }

        /* 报告哈希 (前 8 字节十六进制) */
        {
            char hex[17];
            for (int i = 0; i < 8; i++) {
                hex[i*2] = "0123456789abcdef"[digest[i] >> 4];
                hex[i*2+1] = "0123456789abcdef"[digest[i] & 0xF];
            }
            hex[16] = 0;
            sys_call(SYS_WRITE, VF_LOG_FD, (long long)(unsigned long long)"VF HASH ", 8, 0);
            sys_call(SYS_WRITE, VF_LOG_FD, (long long)(unsigned long long)hex, 16, 0);
            sys_call(SYS_WRITE, VF_LOG_FD, (long long)(unsigned long long)(match ? " OK\n" : " BAD\n"), match ? 4 : 5, 0);
        }
        if (!match) goto out;   /* 校验失败: 中止, 不交解包 */

        /* 转交解包进程: 自建 VMO + 'PKGC' op=2 (VERIFIED) */
        {
            long long vr = sys_call(9, 1, 0, 0, 0);   /* SYS_VMO_CREATE */
            if (vr == 0 || vr == -1) {
                sys_call(SYS_WRITE, VF_LOG_FD, (long long)(unsigned long long)"VF NO HANDOFF\n", 14, 0);
                goto out;
            }
            unsigned char *hv = (unsigned char *)(unsigned long long)vr;
            for (unsigned int i = 0; i < dlen; i++) hv[i] = data[i];
            unsigned slot2 = 0;
            for (int s = 0; s < 8; s++) {
                long long gr2 = sys_call(SYS_VMO_GETADDR, (long long)s, 0, 0, 0);
                if (gr2 != -1 && gr2 != 0 && (unsigned char *)(unsigned long long)gr2 == hv) {
                    slot2 = (unsigned)s;
                    break;
                }
            }
            long long ur = sys_call(SYS_CAP_GET, (long long)13, 0, 0, 0);
            if (ur <= 0 || ur == -1) {
                sys_call(SYS_WRITE, VF_LOG_FD, (long long)(unsigned long long)"VF NO UP EP\n", 12, 0);
                goto out;
            }
            unsigned int up_ep = (unsigned int)(unsigned long long)ur;
            memset(msg, 0, 48);
            msg[0] = 'P'; msg[1] = 'K'; msg[2] = 'G'; msg[3] = 'C';
            msg[4] = 2;                              /* op=VERIFIED */
            msg[8] = (unsigned char)(slot2 & 0xFF);
            msg[9] = (unsigned char)((slot2 >> 8) & 0xFF);
            msg[10] = (unsigned char)((slot2 >> 16) & 0xFF);
            msg[11] = (unsigned char)((slot2 >> 24) & 0xFF);
            msg[12] = (unsigned char)(dlen & 0xFF);
            msg[13] = (unsigned char)((dlen >> 8) & 0xFF);
            msg[14] = (unsigned char)((dlen >> 16) & 0xFF);
            msg[15] = (unsigned char)((dlen >> 24) & 0xFF);
            for (int i = 0; i < 32; i++) msg[16 + i] = want[i];
            sys_call(SYS_IPC_SEND, (long long)up_ep,
                     (long long)(unsigned long long)msg, 48, 0);
        }
    }

out:
    sys_call(SYS_EXIT, 0, 0, 0, 0);
    for (;;) { }
}
