/* mfs_win.c — MFS 的 ring3 端口层与入口（规范 5.1/5.2/5.3 形态）
 *
 * 合规要点：
 *   - MSVC C89（/Za）：只用块注释，声明置于块首，无 VLA、无 __attribute__
 *   - 系统调用走附录 A 的字节数组桩（/Za 下禁用内联汇编）
 *   - 不依赖 .bss/.data：分配一律经 SYS_BRK（内核 bump 分配器，返回清零区）
 *   - 入口 mfs_main，结束时 SYS_EXIT(60)，不得 return
 *   - 平铺产物由 llvm-objcopy 只取 .text；装到 0x400000、代码落在 0x400078
 *
 * 系统调用号：0 read · 1 write(fd) · 2 glyph · 4 send · 5 recv · 6 open
 *             7 wrf · 8 rdf · 11 spawn · 12 yield · 13 fill · 14 sleep
 *             15 brk · 17 blkrd · 18 blkwr · 60 exit
 * 令牌由内核写在 0x3FF000（代码段下方的恒等映射页）
 */

#include "mfs.h"

/* ---- 附录 A：系统调用桩（号, rdi, rsi, rdx, r8 → rax）---- */
#pragma section(".text")
/* [fix 89 轮] 双 ABI 桩: 桩字节必须匹配调用方的参数寄存器约定。
 * MSVC (Win64): 号=rcx, 参=rdx/r8/r9/[rsp+28h]
 * GCC (SysV):   号=rdi, 参=rsi/rdx/rcx/r8
 * 用错 ABI 时寄存器全错位, mfs_main 第一句就崩 (89 轮实测)。 */
#ifdef __GNUC__
static const unsigned char sys_call_code[] = {
    0x57, 0x56,                     /* push rdi; push rsi */
    0x48, 0x89, 0xF8,               /* mov rax, rdi  (号) */
    0x48, 0x89, 0xF7,               /* mov rdi, rsi  (参1) */
    0x48, 0x89, 0xD6,               /* mov rsi, rdx  (参2) */
    0x48, 0x89, 0xCA,               /* mov rdx, rcx  (参3) */
                                    /* r8 = 参4, 直通 */
    0xCD, 0x80,                     /* int 0x80 */
    0x5E, 0x5F,                     /* pop rsi; pop rdi */
    0xC3                            /* ret */
};
#else
__declspec(allocate(".text")) static const unsigned char sys_call_code[] = {
    0x57, 0x56,                     /* push rdi; push rsi */
    0x48, 0x89, 0xC8,               /* mov rax, rcx */
    0x48, 0x89, 0xD7,               /* mov rdi, rdx */
    0x4C, 0x89, 0xC6,               /* mov rsi, r8  */
    0x4C, 0x89, 0xCA,               /* mov rdx, r9  */
    0x4C, 0x8B, 0x44, 0x24, 0x38,   /* mov r8, [rsp+38h] */
    0xCD, 0x80,                     /* int 0x80 */
    0x5E, 0x5F,                     /* pop rsi; pop rdi */
    0xC3                            /* ret */
};
#endif
typedef __int64 (*sys_call_fn)(__int64, __int64, __int64, __int64, __int64);
#define sys_call ((sys_call_fn)sys_call_code)

#define SYS_WRITE   1
#define SYS_IPC_SEND 4
#define SYS_IPC_RECV 5
#define SYS_BRK     15
#define SYS_BLKRD   17
#define SYS_BLKWR   18
#define SYS_EXIT    60

#define TOKEN_ADDR  0x3FF000UL
#define EP_TOKEN_ADDR 0x3FF008UL   /* 本服务自己的 IPC 端点令牌 (内核写) */
#define MFS_SHM_MAX   65536U       /* 请求携带的共享内存上限 */
#define LBA_BASE    20000UL
#define FS_BLOCKS   512U

/* ---- freestanding 运行时（/NODEFAULTLIB 下必须自带）---- */
void* memcpy(void* d, const void* s, unsigned int n)
{
    unsigned char* dp = (unsigned char*)d;
    const unsigned char* sp = (const unsigned char*)s;
    while (n--) *dp++ = *sp++;
    return d;
}
void* memmove(void* d, const void* s, unsigned int n)
{
    unsigned char* dp = (unsigned char*)d;
    const unsigned char* sp = (const unsigned char*)s;
    if (dp < sp) { while (n--) *dp++ = *sp++; }
    else { dp += n; sp += n; while (n--) *--dp = *--sp; }
    return d;
}
void* memset(void* d, int c, unsigned int n)
{
    unsigned char* dp = (unsigned char*)d;
    while (n--) *dp++ = (unsigned char)c;
    return d;
}
int memcmp(const void* a, const void* b, unsigned int n)
{
    const unsigned char* x = (const unsigned char*)a;
    const unsigned char* y = (const unsigned char*)b;
    while (n--) { if (*x != *y) return (int)*x - (int)*y; x++; y++; }
    return 0;
}
unsigned int strlen(const char* s) { unsigned int n = 0; while (s[n]) n++; return n; }
int strcmp(const char* a, const char* b)
{
    while (*a && *a == *b) { a++; b++; }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

/* 分配：内核 SYS_BRK 是 bump 分配器，直接按需切块；头部存长度供 realloc */
void* malloc(unsigned int n)
{
    unsigned int need;
    unsigned int* hdr;
    need = (n + 15U) & ~15U;
    hdr = (unsigned int*)sys_call(SYS_BRK, (__int64)(need + 16U), 0, 0, 0);
    if (hdr == (unsigned int*)(__int64)-1) return (void*)0;  /* 内核失败返回 u64 全 1 */
    hdr[0] = need;
    return (void*)(hdr + 4);           /* 16 字节头 */
}
void free(void* p) { (void)p; }        /* bump 分配器不回收 */
void* calloc(unsigned int n, unsigned int sz)
{
    unsigned int total = n * sz;
    void* p = malloc(total);
    if (p) memset(p, 0, total);
    return p;
}
void* realloc(void* p, unsigned int n)
{
    unsigned int* hdr;
    unsigned int old;
    void* q;
    if (!p) return malloc(n);
    hdr = (unsigned int*)p - 4;
    old = hdr[0];
    q = malloc(n);
    if (!q) return (void*)0;
    memcpy(q, p, old < n ? old : n);
    return q;
}
void abort(void) { for (;;) { } }

/* mfs_log 用到 qsort（插入排序，尺寸上限 64 字节够本用途） */
void qsort(void* base, unsigned int n, unsigned int sz,
           int (*cmp)(const void*, const void*))
{
    unsigned char* b = (unsigned char*)base;
    unsigned int i;
    for (i = 1; i < n; i++) {
        unsigned int k = i;
        while (k > 0 && cmp(b + (k - 1) * sz, b + k * sz) > 0) {
            unsigned char tmp[64];
            unsigned int c;
            unsigned int lim = (sz < 64U) ? sz : 64U;
            for (c = 0; c < lim; c++) tmp[c] = b[k * sz + c];
            for (c = 0; c < lim; c++) b[k * sz + c] = b[(k - 1) * sz + c];
            for (c = 0; c < lim; c++) b[(k - 1) * sz + c] = tmp[c];
            k--;
        }
    }
}

/* ---- 块设备：LBA = LBA_BASE + blk*8，每次 8 扇区 ---- */
static int bd_read(void* ctx, unsigned int blk, void* buf)
{
    long r;
    (void)ctx;
    if (blk >= FS_BLOCKS) return -1;
    r = sys_call(SYS_BLKRD, (__int64)(*(volatile unsigned int*)TOKEN_ADDR),
                 (__int64)(LBA_BASE + (unsigned long)blk * 8UL), 8L, (__int64)(unsigned long long)buf);
    return (r == 0) ? 0 : -1;
}
static int bd_write(void* ctx, unsigned int blk, const void* buf)
{
    long r;
    (void)ctx;
    if (blk >= FS_BLOCKS) return -1;
    r = sys_call(SYS_BLKWR, (__int64)(*(volatile unsigned int*)TOKEN_ADDR),
                 (__int64)(LBA_BASE + (unsigned long)blk * 8UL), 8L, (__int64)(unsigned long long)buf);
    return (r == 0) ? 0 : -1;
}
static int bd_flush(void* ctx) { (void)ctx; return 0; }

static void say(const char* s)
{
    unsigned int n = strlen(s);
    if (n > 64U) n = 64U;
    sys_call(SYS_WRITE, 4L, (__int64)(unsigned long long)s, (__int64)n, 0);  /* fd 4 → 第 21 行 */
}

/* 调试: 标签 + 两位十六进制错误码, 单次写入避免覆盖 */
static void say_code(const char* tag, int rc)
{
    char o[32];
    unsigned int i = 0, v = (unsigned int)(-rc) & 0xFFU;
    while (tag[i] && i < 24U) { o[i] = tag[i]; i++; }
    o[i++] = ' ';
    o[i++] = "0123456789ABCDEF"[(v >> 4) & 15U];
    o[i++] = "0123456789ABCDEF"[v & 15U];
    o[i] = 0;
    sys_call(SYS_WRITE, 4L, (__int64)(unsigned long long)o, (__int64)i, 0);
}

/* ---- 入口：规范要求位于 .text 最前、结束调 SYS_EXIT ---- */
void mfs_main(void)
{
    struct mfs_blockdev bd;
    const unsigned char data[10] = { 'h','e','l','l','o','-','m','f','s',0 };
    unsigned char rb[16];
    int fd;
    int n;

    bd.read = bd_read;
    bd.write = bd_write;
    bd.flush = bd_flush;
    bd.ctx = (void*)0;

    if (mfs_format_bd(&bd, FS_BLOCKS, 128U) != 0) { say("MFS FMT FAIL"); goto out; }
    {
        int mr = mfs_mount_bd(&bd, FS_BLOCKS);
        if (mr != 0) { say_code("MFS MNT FAIL", mr); goto out; }
    }

    fd = mfs_open("/f", MFS_O_CREAT | MFS_O_RDWR);
    if (fd < 0) { say("MFS OPEN FAIL"); goto out; }
    if (mfs_write(fd, data, 10) != 10) { say("MFS WR FAIL"); goto out; }
    mfs_close(fd);

    /* 卸载提交 -> 重挂 -> 重读, 证明数据确实落在块设备上 */
    if (mfs_umount() != 0) { say("MFS UMOUNT FAIL"); goto out; }
    {
        int mr2 = mfs_mount_bd(&bd, FS_BLOCKS);
        if (mr2 != 0) { say_code("MFS REMOUNT FAIL", mr2); goto out; }
    }

    fd = mfs_open("/f", MFS_O_RDONLY);
    if (fd < 0) { say("MFS REOPEN FAIL"); goto out; }
    n = mfs_read(fd, rb, 10);
    if (n != 10 || memcmp(rb, data, 10) != 0) { say("MFS VERIFY FAIL"); goto out; }
    mfs_close(fd);

    say("MFS RING3 OK");

    /* ---- 常驻服务循环 (规范 init §4: fs 在引导表内, 常驻待命) ----
     * 自检通过后不退出, 改为接收 IPC 请求: 客户端经 MFSCLI 令牌页拿到
     * 另一端点, 把 48 字节请求发来, 这里交给 mfs_ipc_handle 处理并回包。
     * 快照命令 (MFS_IPC_SNAP_*) 由此接入实际运行流程。 */
    {
        struct mfs_req req;
        struct mfs_resp resp;
        unsigned char msg[64];
        unsigned long long len_out = 0;
        unsigned int cap_out = 0;
        unsigned int ep = *(volatile unsigned int*)EP_TOKEN_ADDR;
        unsigned char* shm;
        unsigned long long shm_size;

        if (ep == 0U) { say("MFS NO EP"); goto out; }
        shm = (unsigned char*)sys_call(SYS_BRK, (__int64)MFS_SHM_MAX, 0, 0, 0);
        shm_size = (unsigned long long)MFS_SHM_MAX;
        if ((unsigned long long)(__int64)shm == 0xFFFFFFFFFFFFFFFFULL) {
            say("MFS NO SHM"); goto out;
        }

        for (;;) {
            int r;
            __int64 got = sys_call(SYS_IPC_RECV, (__int64)ep,
                                   (__int64)(unsigned long long)msg,
                                   (__int64)sizeof(msg),
                                   (__int64)(unsigned long long)&len_out);
            if (got == 0) {
                /* 收到一条 48 字节请求 */
                unsigned int i = 0;
                unsigned int n = (unsigned int)len_out;
                if (n > sizeof(req)) n = sizeof(req);
                while (i < n) { req.inline_buf[i] = 0U; i++; }
                /* 请求体按小端逐字节拷入结构体 (避免依赖 memcpy) */
                {
                    unsigned char* src = msg;
                    unsigned char* dst = (unsigned char*)&req;
                    unsigned int k = 0;
                    while (k < n) { dst[k] = src[k]; k++; }
                }
                r = mfs_ipc_handle(&req, &resp, shm, (unsigned int)shm_size);
                (void)r;
                /* 应答 48 字节回发 */
                {
                    unsigned char* src = (unsigned char*)&resp;
                    unsigned char* dst = msg;
                    unsigned int k = 0;
                    while (k < sizeof(resp) && k < sizeof(msg)) { dst[k] = src[k]; k++; }
                }
                sys_call(SYS_IPC_SEND, (__int64)ep,
                         (__int64)(unsigned long long)msg,
                         (__int64)sizeof(msg), 0);
            }
        }
    }

out:
    sys_call(SYS_EXIT, 0, 0, 0, 0);
    for (;;) { }
}
