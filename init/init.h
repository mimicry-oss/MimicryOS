/* init/init.h — init 状态机（规范第 4/5/6/7/11 节）
 *
 * 状态机与内核解耦：对外只依赖"收发 IPC、启动进程、终止任务、
 * 读时间、写控制台"这几个函数（主机侧用模拟内核注入）。
 */
#ifndef MIMICRY_INIT_H
#define MIMICRY_INIT_H

#include <stdint.h>

#define INIT_MAX_BOOT      4u      /* 引导表项数上限（规范 8） */
#define INIT_READY_TIMEOUT 300u    /* 30 秒 = 3000 tick（100Hz），测试用缩短版 */
#define INIT_READY_TICKS   30u     /* 主机测试用：30 tick */
#define INIT_FAIL_WINDOW   100u    /* 10 秒窗口（100Hz） */
#define INIT_MAX_FAILS     3u      /* 连续失败上限（规范 5.2） */
#define INIT_REQ_MAX       4096u   /* 请求区 4 KiB */
#define INIT_PATH_MAX      1024u
#define INIT_ARGC_MAX      16u
#define INIT_ARG_MAX       255u
#define INIT_CAPC_MAX      8u
#define INIT_SHUTDOWN_STEP 300u    /* 关机每步 30 秒上限（tick 缩放） */

/* 错误码 */
#define INIT_OK            0
#define INIT_EINVAL       (-1)
#define INIT_EBADREQ      (-2)
#define INIT_EFORBIDDEN   (-3)
#define INIT_ETIMEOUT     (-4)

/* 引导表项（构建时固定，运行期不可修改） */
typedef struct {
    const char* name;          /* "fs" / "svcmgr" */
    uint32_t    program_id;    /* 内嵌程序标识 */
    uint32_t    ready_timeout; /* READY 超时 tick */
} init_boot_entry;

/* 平台接口（模拟内核实现） */
typedef struct {
    /* 启动进程：program_id + 参数；返回任务标识，<0 失败 */
    int  (*spawn)(void* ctx, uint32_t program_id, int task_role);
    /* 终止任务：返回 0 成功 */
    int  (*terminate)(void* ctx, int task_id);
    /* 当前 tick */
    uint32_t (*now)(void* ctx);
    /* 写控制台 */
    void (*console)(void* ctx, const char* msg);
    /* 关机 / 重启 */
    void (*shutdown)(void* ctx);
    void (*reboot)(void* ctx);
    void* ctx;
} init_platform;

/* 任务角色（用于平台回调区分引导组件/服务） */
#define INIT_ROLE_FS         1
#define INIT_ROLE_SVCMGR     2
#define INIT_ROLE_SERVICE    3

/* 事件：注入到状态机 */
typedef enum {
    INIT_EVT_READY = 1,        /* 引导组件 READY，arg=任务标识 */
    INIT_EVT_TASK_EXIT,        /* 任务退出，arg=任务标识 */
    INIT_EVT_TICK,             /* 时钟推进，arg=当前 tick */
    INIT_EVT_SPAWN_REQ,        /* 服务管理器 SPAWN 请求，arg=请求区指针 */
    INIT_EVT_TERMINATE_REQ,    /* 服务管理器 TERMINATE 请求，arg=任务标识 */
    INIT_EVT_SHUTDOWN,         /* SHUTDOWN */
    INIT_EVT_REBOOT            /* REBOOT */
} init_event;

/* init 状态 */
typedef enum {
    INIT_ST_BOOT = 0,          /* 顺序启动引导组件 */
    INIT_ST_READY_WAIT,        /* 等待当前项 READY */
    INIT_ST_RUNNING,           /* 启动完成，正常服务 */
    INIT_ST_HALTED,            /* 连续失败达上限，等待（不退出） */
    INIT_ST_SHUTDOWN,          /* 关机流程中 */
    INIT_ST_REBOOT             /* 重启流程中 */
} init_state;

typedef struct {
    const init_boot_entry* table;
    unsigned               table_count;
    init_platform          plat;
    init_state             state;
    unsigned               boot_index;      /* 当前启动到第几项 */
    int                    boot_task[INIT_MAX_BOOT];  /* 各项任务标识 */
    uint32_t               boot_started[INIT_MAX_BOOT]; /* 启动时刻 tick */
    uint32_t               fail_count[INIT_MAX_BOOT];
    uint32_t               last_fail_tick[INIT_MAX_BOOT];
    /* 由服务管理器请求启动的任务（可终止） */
    int                    managed[64];
    unsigned               managed_count;
    /* 关机步骤状态 */
    unsigned               shutdown_step;
    uint32_t               shutdown_step_tick;
} init_state_t;

/* 初始化：table 为静态引导表（最多 INIT_MAX_BOOT 项）。 */
int init_create(init_state_t* st, const init_boot_entry* table, unsigned count,
                const init_platform* plat);

/* 处理一个事件。返回 INIT_OK 或错误码；任何情况下 init 都不退出。 */
int init_handle(init_state_t* st, init_event evt, uintptr_t arg);

/* 查询当前状态（测试用）。 */
init_state init_get_state(const init_state_t* st);

/* 校验 SPAWN 请求区（规范 6.3/6.6）。返回 INIT_OK 或错误码。
 * 请求区格式见规范 6.3；这里只校验长度/个数/边界，不启动进程。 */
int init_validate_spawn_request(const uint8_t* req, uint32_t len);

#endif /* MIMICRY_INIT_H */
