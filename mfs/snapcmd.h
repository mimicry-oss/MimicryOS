/* snapcmd.h — snapshot shell 命令解析（纯逻辑，主机可测） */
#ifndef MFS_SNAPCMD_H
#define MFS_SNAPCMD_H

#include <stdint.h>

enum {
    SNAPCMD_CREATE = 0x20,
    SNAPCMD_RESTORE = 0x21,
    SNAPCMD_DELETE = 0x22,
    SNAPCMD_LIST = 0x23,
};

struct snapcmd {
    uint32_t op;    /* 对应 MFS_IPC_SNAP_* 操作码 */
    uint32_t arg;   /* RESTORE/DELETE 的快照 id，其余为 0 */
};

/* 解析 "snapshot <subcmd> [id]"，成功返回 0 并填 c，失败返回 -1。 */
int snapcmd_parse(const char* line, struct snapcmd* c);

#endif
