/* svcmgr/test_svcmgr.c — 服务管理器主机测试（规范第 16 节） */
#include "svcmgr.h"
#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { printf("FAIL %d: %s\n", __LINE__, #x); return 1; } } while (0)

typedef struct {
    uint32_t now;
    int      next_task;
    char     spawned[32][SVC_NAME_MAX + 1];
    int      spawn_n;
    int      terminated[32];
    int      term_n;
} mock;

static int m_spawn(void* ctx, const char* label)
{
    mock* m = (mock*)ctx;
    strncpy(m->spawned[m->spawn_n++], label, SVC_NAME_MAX);
    return m->next_task++;
}
static int m_term(void* ctx, int id)
{
    mock* m = (mock*)ctx; m->terminated[m->term_n++] = id; return 0;
}
static uint32_t m_now(void* ctx) { return ((mock*)ctx)->now; }
static svc_platform make_plat(mock* m)
{
    svc_platform p; p.request_spawn = m_spawn; p.request_terminate = m_term;
    p.now = m_now; p.ctx = m; return p;
}

static svc_table make_table(void)
{
    svc_table t; memset(&t, 0, sizeof(t));
    t.count = 3;
    /* fs: run_at_load, provides "fs", always */
    strcpy(t.services[0].label, "fs");
    strcpy(t.services[0].provides[0], "fs"); t.services[0].provides_n = 1;
    t.services[0].keep_alive = KA_ALWAYS; t.services[0].run_at_load = 1;
    /* net: 按需启动, provides "net" */
    strcpy(t.services[1].label, "net");
    strcpy(t.services[1].provides[0], "net"); t.services[1].provides_n = 1;
    strcpy(t.services[1].lookup[0], "fs"); t.services[1].lookup_n = 1;
    t.services[1].keep_alive = KA_ON_FAILURE;
    /* app: lookup net + fs */
    strcpy(t.services[2].label, "app");
    strcpy(t.services[2].lookup[0], "net");
    strcpy(t.services[2].lookup[1], "fs"); t.services[2].lookup_n = 2;
    t.services[2].keep_alive = KA_NEVER;
    return t;
}

static int test_load(void)
{
    mock m; memset(&m, 0, sizeof(m)); m.next_task = 1;
    svc_table t = make_table();
    svcmgr_t mgr; svc_platform p = make_plat(&m);
    CHECK(svcmgr_load(&mgr, &t, &p) == SVC_OK);
    CHECK(mgr.count == 3);
    /* fs run_at_load 已启动 */
    CHECK(svcmgr_state_of(&mgr, "fs") == SS_RUNNING);
    CHECK(m.spawn_n == 1);
    /* net/app 仅加载 */
    CHECK(svcmgr_state_of(&mgr, "net") == SS_LOADED);
    CHECK(svcmgr_state_of(&mgr, "app") == SS_LOADED);
    printf("test_load PASS\n");
    return 0;
}

static int test_bad_table(void)
{
    mock m; memset(&m, 0, sizeof(m)); m.next_task = 1;
    svc_table t = make_table();
    /* 非法字符 label */
    strcpy(t.services[0].label, "Bad/Name");
    CHECK(svc_table_validate(&t) == SVC_EBADTABLE);
    /* 重复 label */
    t = make_table();
    strcpy(t.services[1].label, "fs");
    CHECK(svc_table_validate(&t) == SVC_EBADTABLE);
    /* 重复 provides 名字（跨服务） */
    t = make_table();
    strcpy(t.services[1].provides[0], "fs");
    CHECK(svc_table_validate(&t) == SVC_EBADTABLE);
    /* 加载被拒后已有服务不受影响 */
    svcmgr_t mgr; svc_platform p = make_plat(&m);
    svc_table good = make_table();
    CHECK(svcmgr_load(&mgr, &good, &p) == SVC_OK);
    CHECK(svcmgr_state_of(&mgr, "fs") == SS_RUNNING);
    CHECK(svcmgr_load(&mgr, &t, &p) == SVC_EBADTABLE);
    CHECK(svcmgr_state_of(&mgr, "fs") == SS_RUNNING);
    printf("test_bad_table PASS\n");
    return 0;
}

static int test_on_demand(void)
{
    mock m; memset(&m, 0, sizeof(m)); m.next_task = 1;
    svc_table t = make_table();
    svcmgr_t mgr; svc_platform p = make_plat(&m);
    CHECK(svcmgr_load(&mgr, &t, &p) == SVC_OK);
    /* 向未运行的 net 发第一条消息 → 触发启动 */
    CHECK(svcmgr_handle(&mgr, SVC_EVT_FIRST_MSG, (uintptr_t)"net") == SVC_OK);
    CHECK(svcmgr_state_of(&mgr, "net") == SS_RUNNING);
    CHECK(m.spawn_n == 2);
    /* CHECK_IN 清除失败计数 */
    CHECK(svcmgr_handle(&mgr, SVC_EVT_CHECK_IN, (uintptr_t)"net") == SVC_OK);
    /* 退出后再次触发 */
    int net_task = svcmgr_find(&mgr, "net");
    int id = mgr.svcs[net_task].task_id;
    svcmgr_handle(&mgr, SVC_EVT_SERVICE_EXIT, (uintptr_t)id);
    /* KA_ON_FAILURE 正常退出不重启 → 回到 LOADED/EXITED */
    CHECK(svcmgr_state_of(&mgr, "net") == SS_EXITED);
    m.now = 200; /* 越过节流间隔 */
    CHECK(svcmgr_handle(&mgr, SVC_EVT_FIRST_MSG, (uintptr_t)"net") == SVC_OK);
    CHECK(svcmgr_state_of(&mgr, "net") == SS_RUNNING);
    CHECK(m.spawn_n == 3);
    printf("test_on_demand PASS\n");
    return 0;
}

static int test_lookup(void)
{
    mock m; memset(&m, 0, sizeof(m)); m.next_task = 1;
    svc_table t = make_table();
    svcmgr_t mgr; svc_platform p = make_plat(&m);
    CHECK(svcmgr_load(&mgr, &t, &p) == SVC_OK);
    const char* ok[] = {"app", "net"};
    CHECK(svcmgr_handle(&mgr, SVC_EVT_LOOKUP, (uintptr_t)ok) == SVC_OK);
    const char* denied[] = {"app", "secret"};
    CHECK(svcmgr_handle(&mgr, SVC_EVT_LOOKUP, (uintptr_t)denied) == SVC_EDENIED);
    const char* notfound[] = {"app", "nosuch"};
    CHECK(svcmgr_handle(&mgr, SVC_EVT_LOOKUP, (uintptr_t)notfound) == SVC_EDENIED);
    /* CHECK_IN：非本服务对名字 CHECK_IN 被拒绝（用不存在的 label） */
    CHECK(svcmgr_handle(&mgr, SVC_EVT_CHECK_IN, (uintptr_t)"nobody") == SVC_ENOTFOUND);
    printf("test_lookup PASS\n");
    return 0;
}

static int test_keep_alive(void)
{
    mock m; memset(&m, 0, sizeof(m)); m.next_task = 1;
    svc_table t = make_table();
    svcmgr_t mgr; svc_platform p = make_plat(&m);
    CHECK(svcmgr_load(&mgr, &t, &p) == SVC_OK);
    /* fs KA_ALWAYS：退出后自动重启 */
    int fs = svcmgr_find(&mgr, "fs");
    int fs_id = mgr.svcs[fs].task_id;
    m.now = 200;
    svcmgr_handle(&mgr, SVC_EVT_SERVICE_EXIT, (uintptr_t)fs_id);
    CHECK(svcmgr_state_of(&mgr, "fs") == SS_RUNNING);
    CHECK(m.spawn_n == 2);
    /* app KA_NEVER：给它一个 provides 以便按需启动，退出后不重启 */
    int app = svcmgr_find(&mgr, "app");
    mgr.svcs[app].def.provides[0][0] = 0;
    strcpy(mgr.svcs[app].def.provides[0], "app");
    mgr.svcs[app].def.provides_n = 1;
    CHECK(svcmgr_handle(&mgr, SVC_EVT_FIRST_MSG, (uintptr_t)"app") == SVC_OK);
    int app_id = mgr.svcs[app].task_id;
    m.now = 400;
    svcmgr_handle(&mgr, SVC_EVT_SERVICE_EXIT, (uintptr_t)app_id);
    CHECK(svcmgr_state_of(&mgr, "app") == SS_EXITED);
    printf("test_keep_alive PASS\n");
    return 0;
}

static int test_gen_switch(void)
{
    mock m; memset(&m, 0, sizeof(m)); m.next_task = 1;
    svc_table t = make_table();
    svcmgr_t mgr; svc_platform p = make_plat(&m);
    CHECK(svcmgr_load(&mgr, &t, &p) == SVC_OK);
    /* 新表：删除 app，改 fs 的 keep_alive，新增 svc "new" */
    svc_table t2 = make_table();
    t2.count = 3;
    t2.services[0] = t.services[0];
    t2.services[0].keep_alive = KA_NEVER;   /* 定义变化 → 重启 */
    t2.services[1] = t.services[1];
    strcpy(t2.services[2].label, "new");
    strcpy(t2.services[2].provides[0], "new"); t2.services[2].provides_n = 1;
    CHECK(svcmgr_handle(&mgr, SVC_EVT_GEN_SWITCH, (uintptr_t)&t2) == SVC_OK);
    CHECK(svcmgr_find(&mgr, "app") < 0);            /* 删除 */
    CHECK(svcmgr_find(&mgr, "new") >= 0);           /* 新增 */
    CHECK(mgr.svcs[svcmgr_find(&mgr, "fs")].def.keep_alive == KA_NEVER);
    /* 新表非法：全部保持原状 */
    svc_table bad = make_table();
    strcpy(bad.services[0].label, "BAD");
    CHECK(svcmgr_handle(&mgr, SVC_EVT_GEN_SWITCH, (uintptr_t)&bad) == SVC_EBADTABLE);
    CHECK(svcmgr_find(&mgr, "new") >= 0);
    printf("test_gen_switch PASS\n");
    return 0;
}

int main(void)
{
    if (test_load()) return 1;
    if (test_bad_table()) return 1;
    if (test_on_demand()) return 1;
    if (test_lookup()) return 1;
    if (test_keep_alive()) return 1;
    if (test_gen_switch()) return 1;
    printf("ALL SVCMGR TESTS PASS\n");
    return 0;
}
