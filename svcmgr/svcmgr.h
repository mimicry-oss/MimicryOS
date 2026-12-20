/* svcmgr/svcmgr.h — 服务管理器状态机（规范第 6/7/11/16 节）
 *
 * 状态机与内核解耦：主机侧用模拟内核接口驱动，
 * 可注入端点消息、服务退出、超时、启动失败。
 */
#ifndef MIMICRY_SVCMGR_H
#define MIMICRY_SVCMGR_H

#include <stdint.h>

#define SVC_MAX_SERVICES     8u
#define SVC_MAX_PROVIDES     4u
#define SVC_MAX_LOOKUP       8u
#define SVC_NAME_MAX         31u
#define SVC_CHECKIN_TIMEOUT  300u   /* 30 秒（100Hz 缩放） */
#define SVC_THROTTLE_DEFAULT 100u   /* 10 秒 */
#define SVC_EXIT_TIMEOUT     200u   /* 20 秒 */
#define SVC_MAX_RESTARTS     5u     /* 连续失败上限 */
#define SVC_TABLE_MAX        65536u

#define SVC_OK              0
#define SVC_EINVAL         (-1)
#define SVC_EBADTABLE      (-2)
#define SVC_ENOTFOUND      (-3)
#define SVC_EDENIED        (-4)
#define SVC_EBUSY          (-5)

/* keep_alive 策略（规范 7.2） */
typedef enum { KA_NEVER = 0, KA_ON_FAILURE, KA_ALWAYS } keep_alive_t;

/* 服务状态（规范 7.1） */
typedef enum {
    SS_LOADED = 0, SS_RUNNING, SS_STOPPING, SS_EXITED, SS_FAILED, SS_DISABLED
} svc_state;

/* 服务定义 */
typedef struct {
    char         label[SVC_NAME_MAX + 1];
    char         provides[SVC_MAX_PROVIDES][SVC_NAME_MAX + 1];
    unsigned     provides_n;
    char         lookup[SVC_MAX_LOOKUP][SVC_NAME_MAX + 1];
    unsigned     lookup_n;
    keep_alive_t keep_alive;
    int          run_at_load;
    int          disabled;
    uint32_t     start_interval;   /* 0 = 不周期启动 */
    uint32_t     throttle_interval;
    uint32_t     exit_timeout;
} svc_def;

/* 服务表 */
typedef struct {
    svc_def services[SVC_MAX_SERVICES];
    unsigned count;
} svc_table;

/* 运行时服务记录 */
typedef struct {
    svc_def  def;
    svc_state state;
    int      task_id;          /* 运行中的任务标识，-1 = 无 */
    uint32_t start_tick;
    uint32_t restart_count;
    uint32_t last_fail_tick;
    int      pending_msg;      /* 按需启动暂存的"第一条消息"，简化为布尔 */
} svc_runtime;

/* 平台接口（模拟内核） */
typedef struct {
    int      (*request_spawn)(void* ctx, const char* label);  /* 经 init 启动 */
    int      (*request_terminate)(void* ctx, int task_id);
    uint32_t (*now)(void* ctx);
    void*    ctx;
} svc_platform;

/* 管理器状态 */
typedef struct {
    svc_runtime svcs[SVC_MAX_SERVICES];
    unsigned    count;
    svc_platform plat;
} svcmgr_t;

/* 校验一个服务表（规范 16 加载）：非法字符、重复 label、重复 provides 名字
 * 都整体拒绝。返回 SVC_OK 或错误码。 */
int svc_table_validate(const svc_table* table);

/* 加载服务表：整体校验通过后才替换，并启动 run_at_load 的服务。 */
int svcmgr_load(svcmgr_t* mgr, const svc_table* table, const svc_platform* plat);

/* 事件处理 */
typedef enum {
    SVC_EVT_TICK = 1,
    SVC_EVT_SERVICE_EXIT,     /* arg = task_id */
    SVC_EVT_CHECK_IN,         /* arg = label 字符串指针 */
    SVC_EVT_LOOKUP,           /* arg = {caller_label, name} 指针 */
    SVC_EVT_FIRST_MSG,        /* arg = provides 名字，触发按需启动 */
    SVC_EVT_GEN_SWITCH        /* arg = 新 svc_table 指针 */
} svc_event;

int svcmgr_handle(svcmgr_t* mgr, svc_event evt, uintptr_t arg);

/* 查询服务状态（测试用）：返回索引或 -1。 */
int svcmgr_find(const svcmgr_t* mgr, const char* label);
svc_state svcmgr_state_of(const svcmgr_t* mgr, const char* label);

/* 由平台在启动成功后设置任务标识（模拟 init 应答）。 */
int svcmgr_set_task(svcmgr_t* mgr, const char* label, int task_id);

#endif /* MIMICRY_SVCMGR_H */
