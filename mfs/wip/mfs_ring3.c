/* mfs_ring3.c — MFS 的 ring3 端口层与入口（纯 freestanding C，无 libc）
 *
 * 职责：
 *   1. 提供 mem、str 系列与 bump 分配器（MFS 核心用到 malloc/free/realloc/calloc）
 *   2. 用 int 0x80 实现块设备读写（SYS_BLKRD=17 / SYS_BLKWR=18）
 *   3. _start 入口：格式化一段磁盘区 → 挂载 → 建文件 → 写 → 读回校验 →
 *      结果用 SYS_WRITE(fd=4) 画到屏幕第 21 行 → SYS_EXIT(60)
 *
 * 磁盘区: LBA 20000 起，512 块 × 4096B = 2MB（块 b = LBA 20000 + b*8）
 * 系统调用 ABI: rax=号, rdi/rsi/rdx/r8=参数, 返回 rax, 失败 0xFFFFFFFFFFFFFFFF
 */

typedef unsigned char      u8;
typedef unsigned int       u32;
typedef unsigned long long u64;
typedef unsigned long      usize;

void* memcpy(void* d, const void* s, unsigned int n)
{
    u8* dp = (u8*)d; const u8* sp = (const u8*)s;
    while (n--) *dp++ = *sp++;
    return d;
}
void* memmove(void* d, const void* s, unsigned int n)
{
    u8* dp = (u8*)d; const u8* sp = (const u8*)s;
    if (dp < sp) { while (n--) *dp++ = *sp++; }
    else { dp += n; sp += n; while (n--) *--dp = *--sp; }
    return d;
}
void* memset(void* d, int c, unsigned int n)
{
    u8* dp = (u8*)d;
    while (n--) *dp++ = (u8)c;
    return d;
}
int memcmp(const void* a, const void* b, unsigned int n)
{
    const u8* x = (const u8*)a; const u8* y = (const u8*)b;
    while (n--) { if (*x != *y) return (int)*x - (int)*y; x++; y++; }
    return 0;
}
unsigned int strlen(const char* s) { unsigned int n = 0; while (s[n]) n++; return n; }
int strcmp(const char* a, const char* b)
{
    while (*a && *a == *b) { a++; b++; }
    return (int)(u8)*a - (int)(u8)*b;
}

/* ---- bump 分配器: 头部存长度, free 空操作, realloc 复制 ---- */
#define HEAP_SIZE (192u * 1024u)
static u8  heap[HEAP_SIZE];
static u32 heap_used;

void* malloc(unsigned int n)
{
    u32 need = (n + 15u) & ~15u;
    if (heap_used + need + 16u > HEAP_SIZE) return (void*)0;
    u32* hdr = (u32*)(heap + heap_used);
    hdr[0] = need;                 /* 负载长度 */
    hdr[1] = 0x4D465348u;          /* 'MFSH' 校验 */
    void* p = heap + heap_used + 16u;
    heap_used += need + 16u;
    memset(p, 0, n);
    return p;
}
void free(void* p) { (void)p; }
void* calloc(unsigned int n, unsigned int sz)
{
    u32 total = n * sz;
    void* p = malloc(total);
    if (p) memset(p, 0, total);
    return p;
}
void* realloc(void* p, unsigned int n)
{
    if (!p) return malloc(n);
    u32* hdr = (u32*)((u8*)p - 16u);
    u32 old = hdr[0];
    void* q = malloc(n);
    if (!q) return (void*)0;
    memcpy(q, p, old < n ? old : n);
    return q;
}
void abort(void) { for (;;) { } }

/* ---- 系统调用 ---- */
static long sys1(u64 nr, u64 a)
{
    long r;
    __asm__ volatile("int $0x80" : "=a"(r) : "a"(nr), "D"(a) : "memory");
    return r;
}
static long sys4(u64 nr, u64 a, u64 b, u64 c, u64 d)
{
    long r;
    __asm__ volatile("int $0x80" : "=a"(r) : "a"(nr), "D"(a), "S"(b), "d"(c), "r"(d) : "memory");
    return r;
}

#define SYS_WRITE   1
#define SYS_BLKRD   17
#define SYS_BLKWR   18
#define SYS_EXIT    60

/* 令牌槽: 内核在 spawn 前写入固定的用户可见页 (0x7CF000) */
#define TOKEN_ADDR 0x7CF000u
#define TOKEN() (*(volatile unsigned int*)TOKEN_ADDR)

#define LBA_BASE   20000u
#define FS_BLOCKS  512u

static int bd_read(void* ctx, unsigned int blk, void* buf)
{
    (void)ctx;
    if (blk >= FS_BLOCKS) return -1;
    long r = sys4(SYS_BLKRD, TOKEN(), LBA_BASE + (u64)blk * 8u, 8, (u64)(usize)buf);
    return r == 0 ? 0 : -1;
}
static int bd_write(void* ctx, unsigned int blk, const void* buf)
{
    (void)ctx;
    if (blk >= FS_BLOCKS) return -1;
    long r = sys4(SYS_BLKWR, TOKEN(), LBA_BASE + (u64)blk * 8u, 8, (u64)(usize)buf);
    return r == 0 ? 0 : -1;
}
static int bd_flush(void* ctx) { (void)ctx; return 0; }

#include "mfs.h"

static void puts4(const char* s)
{
    unsigned int n = strlen(s);
    if (n > 64) n = 64;
    sys4(SYS_WRITE, 4, (u64)(usize)s, n, 0);   /* fd 4 → 屏幕第 21 行 */
}

static const char MSG[] = "MFS RING3 OK";
static const unsigned char DATA[] = "hello-mfs";

/* 入口: 由内核 spawn 到 base, 代码位于 .text 最前 */
void _start(void)
{
    sys1(SYS_EXIT, 0x42);
    for (;;) { }
}

#if 0
void _start_orig(void)
{
    puts4("MFS START");
    struct mfs_blockdev bd;
    bd.read = bd_read;
    bd.write = bd_write;
    bd.flush = bd_flush;
    bd.ctx = (void*)0;

    if (mfs_format_bd(&bd, FS_BLOCKS, 128) != 0) { puts4("MFS FMT FAIL"); goto out; }
    puts4("FMT OK");
    if (mfs_mount_bd(&bd, FS_BLOCKS) != 0)       { puts4("MFS MNT FAIL"); goto out; }

    int fd = mfs_open("/f", MFS_O_CREAT | MFS_O_RDWR);
    if (fd < 0) { puts4("MFS OPEN FAIL"); goto out; }
    if (mfs_write(fd, DATA, sizeof(DATA)) != (int)sizeof(DATA)) {
        puts4("MFS WR FAIL"); goto out;
    }
    mfs_close(fd);

    fd = mfs_open("/f", MFS_O_RDONLY);
    if (fd < 0) { puts4("MFS REOPEN FAIL"); goto out; }
    unsigned char rb[32];
    int n = mfs_read(fd, rb, sizeof(DATA));
    if (n != (int)sizeof(DATA) || memcmp(rb, DATA, sizeof(DATA)) != 0) {
        puts4("MFS VERIFY FAIL"); goto out;
    }
    mfs_close(fd);
    puts4(MSG);

out:
    sys1(SYS_EXIT, 0);
    for (;;) { }   /* 规范要求: 不得 return */
}

/* ---- 核心用到但 freestanding 缺失的库函数 ---- */
void qsort(void* base, unsigned int n, unsigned int sz,
           int (*cmp)(const void*, const void*))
{
    unsigned char* b = (unsigned char*)base;
    unsigned int i, j;
    for (i = 1; i < n; i++) {
        unsigned int k = i;
        while (k > 0 && cmp(b + (k - 1) * sz, b + k * sz) > 0) {
            unsigned char tmp[64];
            unsigned int c;
            for (c = 0; c < sz && c < 64; c++) { tmp[c] = b[k * sz + c]; }
            for (c = 0; c < sz && c < 64; c++) { b[k * sz + c] = b[(k - 1) * sz + c]; }
            for (c = 0; c < sz && c < 64; c++) { b[(k - 1) * sz + c] = tmp[c]; }
            k--;
        }
    }
}

/* fortify 版本的 *_chk 兜底（部分发行版 gcc 默认开启） */
void* __memcpy_chk(void* d, const void* s, unsigned int n, unsigned int dl)
{ (void)dl; return memcpy(d, s, n); }
void* __memmove_chk(void* d, const void* s, unsigned int n, unsigned int dl)
{ (void)dl; return memmove(d, s, n); }
void* __memset_chk(void* d, int c, unsigned int n, unsigned int dl)
{ (void)dl; return memset(d, c, n); }
#endif
