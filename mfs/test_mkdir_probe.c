/* test_mkdir_probe.c — 复现包管理器四进程链的 MFS 请求序列 (MKDIR/OPEN/WRITE)。 */
#include "mfs_int.h"
#include <stdio.h>
#include <string.h>
#define BLOCKS 514u
static unsigned char image[BLOCKS * MFS_BLOCK_SIZE];
static struct mfs_blockdev bd;
static int rd(void* c, unsigned int b, void* p)
{ (void)c; if (b >= BLOCKS) return -1; memcpy(p, image + b * 4096u, 4096u); return 0; }
static int wr(void* c, unsigned int b, const void* p)
{ (void)c; if (b >= BLOCKS) return -1; memcpy(image + b * 4096u, p, 4096u); return 0; }
static int fl(void* c) { (void)c; return 0; }

static int call(unsigned op, unsigned fd, unsigned off, unsigned len,
                unsigned arg0, const char* path, const unsigned char* data,
                struct mfs_resp* r)
{
    struct mfs_req q;
    unsigned char shm[2048];
    memset(&q, 0, sizeof(q));
    q.op = (unsigned short)op; q.fd = (unsigned short)fd;
    q.offset = off; q.len = len; q.arg0 = arg0;
    if (path) { memcpy(q.inline_buf, path, strlen(path) + 1u); }
    if (data) memcpy(q.inline_buf, data, len);
    return mfs_ipc_handle(&q, r, shm, sizeof(shm));
}

int main(void)
{
    struct mfs_resp r;
    bd.read = rd; bd.write = wr; bd.flush = fl; bd.ctx = 0;
    if (mfs_format_bd(&bd, BLOCKS, 1024) != 0) { printf("format FAIL\n"); return 1; }
    if (mfs_mount_bd(&bd, BLOCKS) != 0) { printf("mount FAIL\n"); return 1; }
    printf("mount OK\n");

    call(MFS_IPC_MKDIR, 0, 0, 9, 0, "/mimicry", 0, &r);
    printf("mkdir /mimicry -> %d\n", r.status);
    call(MFS_IPC_MKDIR, 0, 0, 15, 0, "/mimicry/store", 0, &r);
    printf("mkdir /mimicry/store -> %d\n", r.status);
    call(MFS_IPC_MKDIR, 0, 0, 13, 0, "/mimicry/gen", 0, &r);
    printf("mkdir /mimicry/gen -> %d\n", r.status);

    call(MFS_IPC_OPEN, 0, 0, 23, 0x31, "/mimicry/store/pkg.bin", 0, &r);
    printf("open pkg.bin -> %d (value=%u)\n", r.status, r.value);
    if (r.status == 0) {
        unsigned fd = r.value;
        unsigned char data[28];
        for (int i = 0; i < 28; i++) data[i] = (unsigned char)(i * 7);
        call(MFS_IPC_WRITE, fd, 0, 24, 0, 0, data, &r);
        printf("write 24 -> %d (%u)\n", r.status, r.value);
        call(MFS_IPC_WRITE, fd, 24, 4, 0, 0, data + 24, &r);
        printf("write 4 -> %d (%u)\n", r.status, r.value);
        call(MFS_IPC_FSYNC, 0, 0, 0, 0, 0, 0, &r);
        printf("fsync -> %d\n", r.status);
        call(MFS_IPC_CLOSE, fd, 0, 0, 0, 0, 0, &r);
        printf("close -> %d\n", r.status);
    }
    return 0;
}
