/* init/test_init.c — init 状态机主机测试（规范第 11 节） */
#include "init.h"
#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { printf("FAIL %d: %s\n", __LINE__, #x); return 1; } } while (0)

/* 模拟内核 */
typedef struct {
    uint32_t now;
    int      next_task;
    int      spawned[64];
    int      spawn_n;
    int      terminated[64];
    int      term_n;
    int      shutdown_called;
    int      reboot_called;
    char     log[2048];
} mock;

static int m_spawn(void* ctx, uint32_t program, int role)
{
    mock* m = (mock*)ctx;
    (void)program; (void)role;
    if (m->spawn_n >= 64) return -1;
    int t = m->next_task++;
    m->spawned[m->spawn_n++] = t;
    return t;
}
static int m_term(void* ctx, int id)
{
    mock* m = (mock*)ctx;
    m->terminated[m->term_n++] = id;
    return 0;
}
static uint32_t m_now(void* ctx) { return ((mock*)ctx)->now; }
static void m_console(void* ctx, const char* msg)
{
    mock* m = (mock*)ctx;
    strncat(m->log, msg, sizeof(m->log) - strlen(m->log) - 1);
    strncat(m->log, "\n", sizeof(m->log) - strlen(m->log) - 1);
}
static void m_shutdown(void* ctx) { ((mock*)ctx)->shutdown_called = 1; }
static void m_reboot(void* ctx) { ((mock*)ctx)->reboot_called = 1; }

static const init_boot_entry BOOT[] = {
    { "fs", 100, 30 },
    { "svcmgr", 200, 30 },
};

static init_platform make_plat(mock* m)
{
    init_platform p;
    p.spawn = m_spawn; p.terminate = m_term; p.now = m_now;
    p.console = m_console; p.shutdown = m_shutdown; p.reboot = m_reboot;
    p.ctx = m;
    return p;
}

static int test_order(void)
{
    mock m; memset(&m, 0, sizeof(m)); m.next_task = 1;
    init_state_t st;
    init_platform p = make_plat(&m);
    CHECK(init_create(&st, BOOT, 2, &p) == INIT_OK);
    /* create 后第一项已启动 */
    CHECK(m.spawn_n == 1);
    CHECK(init_get_state(&st) == INIT_ST_READY_WAIT);
    /* svcmgr 不得在 fs READY 之前启动 */
    CHECK(init_handle(&st, INIT_EVT_READY, (uintptr_t)m.spawned[0]) == INIT_OK);
    CHECK(m.spawn_n == 2); /* 现在才启动 svcmgr */
    CHECK(init_handle(&st, INIT_EVT_READY, (uintptr_t)m.spawned[1]) == INIT_OK);
    CHECK(init_get_state(&st) == INIT_ST_RUNNING);
    printf("test_order PASS\n");
    return 0;
}

static int test_ready_timeout(void)
{
    mock m; memset(&m, 0, sizeof(m)); m.next_task = 1;
    init_state_t st;
    init_platform p = make_plat(&m);
    CHECK(init_create(&st, BOOT, 2, &p) == INIT_OK);
    CHECK(m.spawn_n == 1);
    /* 推进时间超过 READY 超时，触发 TICK */
    m.now = 31;
    init_handle(&st, INIT_EVT_TICK, 0);
    /* fs 被终止并重启（重新 spawn），失败计数 +1 */
    CHECK(m.term_n >= 1);
    CHECK(m.spawn_n == 2);
    CHECK(init_get_state(&st) == INIT_ST_READY_WAIT);
    printf("test_ready_timeout PASS\n");
    return 0;
}

static int test_cascade_restart(void)
{
    mock m; memset(&m, 0, sizeof(m)); m.next_task = 1;
    init_state_t st;
    init_platform p = make_plat(&m);
    CHECK(init_create(&st, BOOT, 2, &p) == INIT_OK);
    /* 正常启动完成 */
    init_handle(&st, INIT_EVT_TICK, 0);
    init_handle(&st, INIT_EVT_READY, (uintptr_t)m.spawned[0]);
    init_handle(&st, INIT_EVT_READY, (uintptr_t)m.spawned[1]);
    CHECK(init_get_state(&st) == INIT_ST_RUNNING);
    /* 注入一个服务管理器请求启动的服务 */
    uint8_t req[64] = {0};
    req[0] = 3; req[4] = 0; req[8] = 0;  /* path_len=3, argc=0, capc=0 */
    memcpy(req + 12, "abc", 3);
    CHECK(init_handle(&st, INIT_EVT_SPAWN_REQ, (uintptr_t)req) == INIT_OK);
    CHECK(m.spawn_n == 3); /* fs, svcmgr, service */
    /* fs 异常退出 → 级联终止 svcmgr 和 service，重启 fs */
    int fs_task = m.spawned[0];
    m.now = 200; /* 重置失败窗口 */
    init_handle(&st, INIT_EVT_TASK_EXIT, (uintptr_t)fs_task);
    CHECK(m.term_n >= 3); /* svcmgr + service + fs */
    CHECK(init_get_state(&st) == INIT_ST_READY_WAIT);
    printf("test_cascade_restart PASS\n");
    return 0;
}

static int test_fail_limit(void)
{
    mock m; memset(&m, 0, sizeof(m)); m.next_task = 1;
    init_state_t st;
    init_platform p = make_plat(&m);
    CHECK(init_create(&st, BOOT, 2, &p) == INIT_OK);
    /* create 已启动 fs（started=0）。连续 3 次 READY 超时，每次间隔 <100 tick 窗口 → HALTED */
    for (int i = 1; i <= 3; i++) {
        m.now = (uint32_t)(i * 31);                  /* 31, 62, 93：相邻间隔 31 < 100 */
        init_handle(&st, INIT_EVT_TICK, 0);          /* READY 超时 → 失败重启 */
    }
    CHECK(init_get_state(&st) == INIT_ST_HALTED);
    /* HALTED 后 init 不退出：仍接受 TICK 且状态不变 */
    CHECK(init_handle(&st, INIT_EVT_TICK, 0) == INIT_OK);
    CHECK(init_get_state(&st) == INIT_ST_HALTED);
    printf("test_fail_limit PASS\n");
    return 0;
}

static int test_spawn_validate(void)
{
    /* 合法请求 */
    uint8_t good[64] = {0};
    good[0] = 3; good[4] = 1; good[8] = 0;  /* path_len=3, argc=1, capc=0 */
    memcpy(good + 12, "abc", 3);
    good[15] = 2; good[16] = 0; good[17] = 0; good[18] = 0; /* arg len=2 */
    good[19] = 'x'; good[20] = 'y';
    CHECK(init_validate_spawn_request(good, 21) == INIT_OK);

    /* 越界 path_len */
    uint8_t bad[16] = {0};
    bad[0] = 0xFF; bad[1] = 0xFF; bad[2] = 0xFF; bad[3] = 0x7F;
    CHECK(init_validate_spawn_request(bad, 16) == INIT_EBADREQ);
    /* argc 超限 */
    memset(bad, 0, sizeof(bad)); bad[4] = 0xFF;
    CHECK(init_validate_spawn_request(bad, 16) == INIT_EBADREQ);
    /* capc 超限 */
    memset(bad, 0, sizeof(bad)); bad[8] = 0xFF;
    CHECK(init_validate_spawn_request(bad, 16) == INIT_EBADREQ);
    /* 请求区截断 */
    CHECK(init_validate_spawn_request(good, 10) == INIT_EBADREQ);
    printf("test_spawn_validate PASS\n");
    return 0;
}

static int test_terminate_source(void)
{
    mock m; memset(&m, 0, sizeof(m)); m.next_task = 1;
    init_state_t st;
    init_platform p = make_plat(&m);
    CHECK(init_create(&st, BOOT, 2, &p) == INIT_OK);
    init_handle(&st, INIT_EVT_READY, (uintptr_t)m.spawned[0]);
    init_handle(&st, INIT_EVT_READY, (uintptr_t)m.spawned[1]);
    /* 尝试终止引导组件 fs → 拒绝（规范 6.4） */
    CHECK(init_handle(&st, INIT_EVT_TERMINATE_REQ, (uintptr_t)m.spawned[0]) == INIT_EFORBIDDEN);
    /* 终止不存在的任务 → 拒绝 */
    CHECK(init_handle(&st, INIT_EVT_TERMINATE_REQ, 999) == INIT_EFORBIDDEN);
    printf("test_terminate_source PASS\n");
    return 0;
}

static int test_shutdown(void)
{
    mock m; memset(&m, 0, sizeof(m)); m.next_task = 1;
    init_state_t st;
    init_platform p = make_plat(&m);
    CHECK(init_create(&st, BOOT, 2, &p) == INIT_OK);
    init_handle(&st, INIT_EVT_READY, (uintptr_t)m.spawned[0]);
    init_handle(&st, INIT_EVT_READY, (uintptr_t)m.spawned[1]);
    /* SHUTDOWN：4 步，每步需 tick 推进 */
    CHECK(init_handle(&st, INIT_EVT_SHUTDOWN, 0) == INIT_OK);
    for (int i = 0; i < 4; i++) { m.now += 301; init_handle(&st, INIT_EVT_TICK, 0); }
    CHECK(m.shutdown_called == 1);
    CHECK(m.reboot_called == 0);

    /* REBOOT */
    mock m2; memset(&m2, 0, sizeof(m2)); m2.next_task = 1;
    init_state_t st2;
    init_platform p2 = make_plat(&m2);
    CHECK(init_create(&st2, BOOT, 2, &p2) == INIT_OK);
    init_handle(&st2, INIT_EVT_READY, (uintptr_t)m2.spawned[0]);
    init_handle(&st2, INIT_EVT_READY, (uintptr_t)m2.spawned[1]);
    CHECK(init_handle(&st2, INIT_EVT_REBOOT, 0) == INIT_OK);
    for (int i = 0; i < 4; i++) { m2.now += 301; init_handle(&st2, INIT_EVT_TICK, 0); }
    CHECK(m2.reboot_called == 1);
    CHECK(m2.shutdown_called == 0);
    printf("test_shutdown PASS\n");
    return 0;
}

int main(void)
{
    if (test_order()) return 1;
    if (test_ready_timeout()) return 1;
    if (test_cascade_restart()) return 1;
    if (test_fail_limit()) return 1;
    if (test_spawn_validate()) return 1;
    if (test_terminate_source()) return 1;
    if (test_shutdown()) return 1;
    printf("ALL INIT TESTS PASS\n");
    return 0;
}
