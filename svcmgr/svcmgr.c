/* svcmgr/svcmgr.c — 服务管理器状态机（规范 6/7/11/16） */
#include "svcmgr.h"
#include <string.h>

static int name_valid(const char* s)
{
    if (!s || !*s) return 0;
    size_t n = strlen(s);
    if (n > SVC_NAME_MAX) return 0;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
              c == '.' || c == '-' || c == '_')) return 0;
    }
    return 1;
}

int svc_table_validate(const svc_table* table)
{
    if (!table || table->count > SVC_MAX_SERVICES) return SVC_EBADTABLE;
    for (unsigned i = 0; i < table->count; i++) {
        const svc_def* d = &table->services[i];
        if (!name_valid(d->label)) return SVC_EBADTABLE;
        if (d->provides_n > SVC_MAX_PROVIDES || d->lookup_n > SVC_MAX_LOOKUP)
            return SVC_EBADTABLE;
        /* 重复 label */
        for (unsigned j = 0; j < i; j++)
            if (strcmp(table->services[j].label, d->label) == 0) return SVC_EBADTABLE;
        /* provides 名字合法且不重复（跨服务也不可重复） */
        for (unsigned a = 0; a < d->provides_n; a++) {
            if (!name_valid(d->provides[a])) return SVC_EBADTABLE;
            for (unsigned b = 0; b < a; b++)
                if (strcmp(d->provides[a], d->provides[b]) == 0) return SVC_EBADTABLE;
            for (unsigned j = 0; j < table->count; j++) {
                if (j == i) continue;
                for (unsigned b = 0; b < table->services[j].provides_n; b++)
                    if (strcmp(d->provides[a], table->services[j].provides[b]) == 0)
                        return SVC_EBADTABLE;
            }
        }
        for (unsigned a = 0; a < d->lookup_n; a++)
            if (!name_valid(d->lookup[a])) return SVC_EBADTABLE;
    }
    return SVC_OK;
}

int svcmgr_find(const svcmgr_t* mgr, const char* label)
{
    if (!mgr || !label) return -1;
    for (unsigned i = 0; i < mgr->count; i++)
        if (strcmp(mgr->svcs[i].def.label, label) == 0) return (int)i;
    return -1;
}

svc_state svcmgr_state_of(const svcmgr_t* mgr, const char* label)
{
    int i = svcmgr_find(mgr, label);
    return i < 0 ? SS_EXITED : mgr->svcs[i].state;
}

static int start_service(svcmgr_t* mgr, svc_runtime* s)
{
    if (s->state == SS_DISABLED || s->state == SS_FAILED) return SVC_EDENIED;
    uint32_t now = mgr->plat.now(mgr->plat.ctx);
    /* 节流：两次启动间隔 >= throttle_interval */
    if (s->start_tick && now - s->start_tick < s->def.throttle_interval)
        return SVC_EBUSY;
    int task = mgr->plat.request_spawn(mgr->plat.ctx, s->def.label);
    if (task < 0) {
        s->last_fail_tick = now;
        if (++s->restart_count >= SVC_MAX_RESTARTS) s->state = SS_FAILED;
        return SVC_EINVAL;
    }
    s->task_id = task;
    s->start_tick = now;
    s->state = SS_RUNNING;
    return SVC_OK;
}

int svcmgr_set_task(svcmgr_t* mgr, const char* label, int task_id)
{
    int i = svcmgr_find(mgr, label);
    if (i < 0) return SVC_ENOTFOUND;
    mgr->svcs[i].task_id = task_id;
    return SVC_OK;
}

int svcmgr_load(svcmgr_t* mgr, const svc_table* table, const svc_platform* plat)
{
    if (!mgr || !plat) return SVC_EINVAL;
    int r = svc_table_validate(table);
    if (r != SVC_OK) return r;              /* 整体拒绝，已有服务不受影响 */
    memset(mgr, 0, sizeof(*mgr));
    mgr->plat = *plat;
    mgr->count = table->count;
    for (unsigned i = 0; i < table->count; i++) {
        mgr->svcs[i].def = table->services[i];
        mgr->svcs[i].task_id = -1;
        mgr->svcs[i].state = table->services[i].disabled ? SS_DISABLED : SS_LOADED;
        if (!table->services[i].throttle_interval)
            mgr->svcs[i].def.throttle_interval = SVC_THROTTLE_DEFAULT;
        if (!table->services[i].exit_timeout)
            mgr->svcs[i].def.exit_timeout = SVC_EXIT_TIMEOUT;
    }
    /* run_at_load 的服务立即启动 */
    for (unsigned i = 0; i < mgr->count; i++)
        if (mgr->svcs[i].def.run_at_load && mgr->svcs[i].state != SS_DISABLED)
            start_service(mgr, &mgr->svcs[i]);
    return SVC_OK;
}

static int lookup_name(svcmgr_t* mgr, const char* caller, const char* name)
{
    int ci = svcmgr_find(mgr, caller);
    if (ci < 0) return SVC_EDENIED;
    /* 只能在自己的 lookup 列表里查找 */
    int allowed = 0;
    for (unsigned i = 0; i < mgr->svcs[ci].def.lookup_n; i++)
        if (strcmp(mgr->svcs[ci].def.lookup[i], name) == 0) { allowed = 1; break; }
    if (!allowed) return SVC_EDENIED;
    /* 名字存在？ */
    for (unsigned i = 0; i < mgr->count; i++)
        for (unsigned j = 0; j < mgr->svcs[i].def.provides_n; j++)
            if (strcmp(mgr->svcs[i].def.provides[j], name) == 0) return SVC_OK;
    return SVC_ENOTFOUND;
}

static int check_in(svcmgr_t* mgr, const char* label)
{
    int i = svcmgr_find(mgr, label);
    if (i < 0) return SVC_ENOTFOUND;
    svc_runtime* s = &mgr->svcs[i];
    if (s->state != SS_RUNNING) return SVC_EDENIED;
    s->restart_count = 0;                  /* 成功 CHECK_IN 清除失败计数 */
    return SVC_OK;
}

static void service_exit(svcmgr_t* mgr, int task_id)
{
    for (unsigned i = 0; i < mgr->count; i++) {
        svc_runtime* s = &mgr->svcs[i];
        if (s->task_id != task_id) continue;
        s->task_id = -1;
        s->state = SS_EXITED;
        uint32_t now = mgr->plat.now(mgr->plat.ctx);
        /* 连续失败计数（在 throttle 窗口内） */
        if (now - s->last_fail_tick < s->def.throttle_interval) {
            if (++s->restart_count >= SVC_MAX_RESTARTS) { s->state = SS_FAILED; return; }
        } else s->restart_count = 1;
        s->last_fail_tick = now;
        /* keep_alive 决策 */
        int restart = (s->def.keep_alive == KA_ALWAYS);
        if (restart) start_service(mgr, s);
        return;
    }
}

static void tick(svcmgr_t* mgr)
{
    uint32_t now = mgr->plat.now(mgr->plat.ctx);
    for (unsigned i = 0; i < mgr->count; i++) {
        svc_runtime* s = &mgr->svcs[i];
        /* CHECK_IN 超时：启动后 30 秒没 CHECK_IN → 终止并记失败（简化：
         * 用 pending_msg 表示"还没 CHECK_IN"，实际应由 CHECK_IN 清除） */
        if (s->state == SS_RUNNING && s->task_id >= 0 &&
            now - s->start_tick >= SVC_CHECKIN_TIMEOUT && s->pending_msg) {
            mgr->plat.request_terminate(mgr->plat.ctx, s->task_id);
            s->task_id = -1;
            s->state = SS_EXITED;
            s->last_fail_tick = now;
            if (++s->restart_count >= SVC_MAX_RESTARTS) s->state = SS_FAILED;
        }
        /* 周期启动 */
        if (s->def.start_interval && s->state == SS_EXITED &&
            now - s->start_tick >= s->def.start_interval)
            start_service(mgr, s);
    }
}

static int generation_switch(svcmgr_t* mgr, const svc_table* table)
{
    /* 先校验整个新表；失败则不改变任何服务 */
    int r = svc_table_validate(table);
    if (r != SVC_OK) return r;
    unsigned i = 0;
    while (i < mgr->count) {
        svc_runtime* s = &mgr->svcs[i];
        const svc_def* nd = 0;
        for (unsigned j = 0; j < table->count; j++)
            if (strcmp(table->services[j].label, s->def.label) == 0) {
                nd = &table->services[j]; break;
            }
        if (!nd) {
            /* 新世代中不存在：停止并卸载（真正从列表移除） */
            if (s->task_id >= 0) mgr->plat.request_terminate(mgr->plat.ctx, s->task_id);
            for (unsigned k = i; k + 1 < mgr->count; k++)
                mgr->svcs[k] = mgr->svcs[k + 1];
            mgr->count--;
            continue;   /* 不递增 i，检查前移来的服务 */
        } else if (memcmp(nd, &s->def, sizeof(svc_def)) != 0) {
            /* 定义变化：停止、卸载、按新定义加载 */
            if (s->task_id >= 0) mgr->plat.request_terminate(mgr->plat.ctx, s->task_id);
            s->def = *nd; s->state = SS_LOADED; s->task_id = -1;
            s->restart_count = 0;
            if (s->def.run_at_load && !s->def.disabled) start_service(mgr, s);
        }
        /* 定义未变化：保持运行，不重启 */
        i++;
    }
    /* 新增服务 */
    for (unsigned j = 0; j < table->count; j++) {
        if (svcmgr_find(mgr, table->services[j].label) < 0) {
            svc_runtime* s = &mgr->svcs[mgr->count++];
            memset(s, 0, sizeof(*s));
            s->def = table->services[j];
            s->task_id = -1;
            s->state = s->def.disabled ? SS_DISABLED : SS_LOADED;
            if (s->def.run_at_load && !s->def.disabled) start_service(mgr, s);
        }
    }
    return SVC_OK;
}

int svcmgr_handle(svcmgr_t* mgr, svc_event evt, uintptr_t arg)
{
    if (!mgr) return SVC_EINVAL;
    switch (evt) {
    case SVC_EVT_TICK:
        tick(mgr); return SVC_OK;
    case SVC_EVT_SERVICE_EXIT:
        service_exit(mgr, (int)arg); return SVC_OK;
    case SVC_EVT_CHECK_IN:
        return check_in(mgr, (const char*)arg);
    case SVC_EVT_LOOKUP: {
        const char** pa = (const char**)arg;
        if (!pa || !pa[0] || !pa[1]) return SVC_EINVAL;
        return lookup_name(mgr, pa[0], pa[1]);
    }
    case SVC_EVT_FIRST_MSG: {
        /* 按需启动：消息对应的 provides 名字 → 找到服务并启动 */
        const char* name = (const char*)arg;
        for (unsigned i = 0; i < mgr->count; i++)
            for (unsigned j = 0; j < mgr->svcs[i].def.provides_n; j++)
                if (strcmp(mgr->svcs[i].def.provides[j], name) == 0) {
                    mgr->svcs[i].pending_msg = 1;
                    return start_service(mgr, &mgr->svcs[i]);
                }
        return SVC_ENOTFOUND;
    }
    case SVC_EVT_GEN_SWITCH:
        return generation_switch(mgr, (const svc_table*)arg);
    default:
        return SVC_EINVAL;
    }
}
