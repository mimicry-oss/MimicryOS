/* init/init.c — init 状态机（规范 4/5/6/7/11 节） */
#include "init.h"
#include <string.h>

static int boot_start(init_state_t* st, unsigned idx);

int init_create(init_state_t* st, const init_boot_entry* table, unsigned count,
                const init_platform* plat)
{
    if (!st || !table || !plat || count == 0 || count > INIT_MAX_BOOT)
        return INIT_EINVAL;
    memset(st, 0, sizeof(*st));
    st->table = table;
    st->table_count = count;
    st->plat = *plat;
    st->state = INIT_ST_BOOT;
    for (unsigned i = 0; i < INIT_MAX_BOOT; i++) st->boot_task[i] = -1;
    /* init 一被内核拉起就立即启动引导表第一项（规范 5.1） */
    return boot_start(st, 0);
}

init_state init_get_state(const init_state_t* st)
{
    return st ? st->state : INIT_ST_HALTED;
}

/* 启动引导表的第 idx 项 */
static int boot_start(init_state_t* st, unsigned idx)
{
    const init_boot_entry* e = &st->table[idx];
    int role = (idx == 0) ? INIT_ROLE_FS :
               (idx == 1 && st->table_count > 1) ? INIT_ROLE_SVCMGR : INIT_ROLE_SERVICE;
    int task = st->plat.spawn(st->plat.ctx, e->program_id, role);
    if (task < 0) {
        /* 启动失败也记为一次失败 */
        uint32_t now = st->plat.now(st->plat.ctx);
        st->fail_count[idx]++;
        st->last_fail_tick[idx] = now;
        st->plat.console(st->plat.ctx, "init: boot start failed");
        if (st->fail_count[idx] >= INIT_MAX_FAILS) {
            st->state = INIT_ST_HALTED;
            st->plat.console(st->plat.ctx, "init: max fails, halting (no exit)");
        }
        return INIT_EINVAL;
    }
    st->boot_task[idx] = task;
    st->boot_started[idx] = st->plat.now(st->plat.ctx);
    st->boot_index = idx;
    st->state = INIT_ST_READY_WAIT;
    return INIT_OK;
}

/* 记录一次失败并按 5.2 处理重启 */
static void record_fail_and_restart(init_state_t* st, unsigned idx)
{
    uint32_t now = st->plat.now(st->plat.ctx);
    /* 相邻失败间隔 < 10 秒才算连续失败 */
    if (now - st->last_fail_tick[idx] >= INIT_FAIL_WINDOW)
        st->fail_count[idx] = 0;
    st->fail_count[idx]++;
    st->last_fail_tick[idx] = now;

    if (st->fail_count[idx] >= INIT_MAX_FAILS) {
        st->state = INIT_ST_HALTED;
        st->plat.console(st->plat.ctx, "init: repeated failure, waiting (no exit)");
        return;
    }

    /* 级联：终止该项之后的所有项，以及服务管理器请求启动的所有进程 */
    for (unsigned i = idx + 1; i < st->table_count; i++) {
        if (st->boot_task[i] >= 0) {
            st->plat.terminate(st->plat.ctx, st->boot_task[i]);
            st->boot_task[i] = -1;
        }
    }
    for (unsigned i = 0; i < st->managed_count; i++)
        if (st->managed[i] >= 0) st->plat.terminate(st->plat.ctx, st->managed[i]);
    st->managed_count = 0;

    /* 重启该项 */
    st->plat.terminate(st->plat.ctx, st->boot_task[idx]);
    st->boot_task[idx] = -1;
    st->state = INIT_ST_BOOT;
    boot_start(st, idx);
}

/* 检查 READY 超时 */
static void check_ready_timeout(init_state_t* st)
{
    if (st->state != INIT_ST_READY_WAIT) return;
    unsigned idx = st->boot_index;
    uint32_t now = st->plat.now(st->plat.ctx);
    if (now - st->boot_started[idx] >= st->table[idx].ready_timeout) {
        st->plat.console(st->plat.ctx, "init: READY timeout");
        record_fail_and_restart(st, idx);
    }
}

int init_validate_spawn_request(const uint8_t* req, uint32_t len)
{
    if (!req || len < 12 || len > INIT_REQ_MAX) return INIT_EBADREQ;
    uint32_t off = 0;
    uint32_t path_len = (uint32_t)req[off] | ((uint32_t)req[off+1] << 8) |
                        ((uint32_t)req[off+2] << 16) | ((uint32_t)req[off+3] << 24);
    off += 4;
    uint32_t argc = (uint32_t)req[off] | ((uint32_t)req[off+1] << 8) |
                    ((uint32_t)req[off+2] << 16) | ((uint32_t)req[off+3] << 24);
    off += 4;
    uint32_t capc = (uint32_t)req[off] | ((uint32_t)req[off+1] << 8) |
                    ((uint32_t)req[off+2] << 16) | ((uint32_t)req[off+3] << 24);
    off += 4;
    if (path_len == 0 || path_len > INIT_PATH_MAX) return INIT_EBADREQ;
    if (argc > INIT_ARGC_MAX || capc > INIT_CAPC_MAX) return INIT_EBADREQ;
    if (off + path_len > len) return INIT_EBADREQ;
    off += path_len;
    /* argc 个参数：每个 u32 长度 + 字节 */
    for (uint32_t i = 0; i < argc; i++) {
        if (off + 4 > len) return INIT_EBADREQ;
        uint32_t alen = (uint32_t)req[off] | ((uint32_t)req[off+1] << 8) |
                        ((uint32_t)req[off+2] << 16) | ((uint32_t)req[off+3] << 24);
        off += 4;
        if (alen > INIT_ARG_MAX || off + alen > len) return INIT_EBADREQ;
        off += alen;
    }
    /* capc 个能力：每个 u32 标识 */
    if (off + capc * 4u > len) return INIT_EBADREQ;
    return INIT_OK;
}

static int do_spawn(init_state_t* st, const uint8_t* req)
{
    if (init_validate_spawn_request(req, INIT_REQ_MAX) != INIT_OK)
        return INIT_EBADREQ;
    /* 合法：启动一个新服务进程（program_id 用请求区里路径的哈希简化） */
    uint32_t program = 0x1000u;
    int task = st->plat.spawn(st->plat.ctx, program, INIT_ROLE_SERVICE);
    if (task < 0) return INIT_EINVAL;
    if (st->managed_count < sizeof(st->managed) / sizeof(st->managed[0]))
        st->managed[st->managed_count++] = task;
    return INIT_OK;
}

static int do_terminate(init_state_t* st, int task)
{
    /* 只能终止由服务管理器请求启动的任务，不得终止引导组件或 init 自己 */
    for (unsigned i = 0; i < st->managed_count; i++) {
        if (st->managed[i] == task) {
            st->plat.terminate(st->plat.ctx, task);
            /* 前移删除 */
            for (unsigned j = i; j + 1 < st->managed_count; j++)
                st->managed[j] = st->managed[j + 1];
            st->managed_count--;
            return INIT_OK;
        }
    }
    return INIT_EFORBIDDEN;
}

/* 关机流程（规范 7）：每步超时后仍继续 */
static void shutdown_step_advance(init_state_t* st)
{
    uint32_t now = st->plat.now(st->plat.ctx);
    if (now - st->shutdown_step_tick < INIT_SHUTDOWN_STEP) return;
    switch (st->shutdown_step) {
    case 0: /* 要求服务管理器停服 —— 模拟：直接推进 */
        st->plat.console(st->plat.ctx, "init: shutdown step 1 (svcmgr stop)");
        break;
    case 1:
        st->plat.console(st->plat.ctx, "init: shutdown step 2 (fs sync)");
        break;
    case 2:
        for (unsigned i = 0; i < st->managed_count; i++)
            st->plat.terminate(st->plat.ctx, st->managed[i]);
        st->managed_count = 0;
        break;
    case 3:
        if (st->state == INIT_ST_SHUTDOWN) st->plat.shutdown(st->plat.ctx);
        else st->plat.reboot(st->plat.ctx);
        return;
    }
    st->shutdown_step++;
    st->shutdown_step_tick = now;
}

int init_handle(init_state_t* st, init_event evt, uintptr_t arg)
{
    if (!st) return INIT_EINVAL;
    /* 安全红线 1：init 任何情况下都不退出；HALTED 状态只响应关机/时钟 */
    if (st->state == INIT_ST_HALTED &&
        evt != INIT_EVT_TICK && evt != INIT_EVT_SHUTDOWN && evt != INIT_EVT_REBOOT)
        return INIT_OK;

    switch (evt) {
    case INIT_EVT_TICK:
        /* 推进关机步骤或检查 READY 超时 */
        if (st->state == INIT_ST_SHUTDOWN || st->state == INIT_ST_REBOOT)
            shutdown_step_advance(st);
        else
            check_ready_timeout(st);
        return INIT_OK;

    case INIT_EVT_READY:
        if (st->state == INIT_ST_READY_WAIT) {
            unsigned idx = st->boot_index;
            if ((int)arg != st->boot_task[idx]) return INIT_OK; /* 非当前项的 READY 忽略 */
            st->boot_index++;
            if (st->boot_index >= st->table_count) {
                st->state = INIT_ST_RUNNING;
                st->plat.console(st->plat.ctx, "init: all boot components READY");
            } else {
                boot_start(st, st->boot_index);
            }
        }
        return INIT_OK;

    case INIT_EVT_TASK_EXIT:
        /* 引导组件退出：异常，级联重启 */
        for (unsigned i = 0; i < st->table_count; i++) {
            if (st->boot_task[i] == (int)arg) {
                record_fail_and_restart(st, i);
                return INIT_OK;
            }
        }
        /* 服务进程退出：从管理列表移除，不记为 init 失败 */
        for (unsigned i = 0; i < st->managed_count; i++) {
            if (st->managed[i] == (int)arg) {
                for (unsigned j = i; j + 1 < st->managed_count; j++)
                    st->managed[j] = st->managed[j + 1];
                st->managed_count--;
                return INIT_OK;
            }
        }
        return INIT_OK;

    case INIT_EVT_SPAWN_REQ:
        return do_spawn(st, (const uint8_t*)arg);

    case INIT_EVT_TERMINATE_REQ:
        return do_terminate(st, (int)arg);

    case INIT_EVT_SHUTDOWN:
    case INIT_EVT_REBOOT:
        st->state = (evt == INIT_EVT_SHUTDOWN) ? INIT_ST_SHUTDOWN : INIT_ST_REBOOT;
        st->shutdown_step = 0;
        st->shutdown_step_tick = st->plat.now(st->plat.ctx);
        return INIT_OK;

    default:
        return INIT_EINVAL;
    }
}
