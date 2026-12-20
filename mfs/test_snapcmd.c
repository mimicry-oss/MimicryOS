/* test_snapcmd.c — 快照 shell 命令解析/校验的主机侧测试 */
#include <stdio.h>
#include <string.h>
#include "snapcmd.h"

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

int main(void)
{
    struct snapcmd c;

    /* create: 无参数 */
    CHECK(snapcmd_parse("snapshot create", &c) == 0);
    CHECK(c.op == SNAPCMD_CREATE);
    CHECK(c.arg == 0u);

    /* list: 无参数 */
    CHECK(snapcmd_parse("snapshot list", &c) == 0);
    CHECK(c.op == SNAPCMD_LIST);

    /* restore: 需要十进制 id */
    CHECK(snapcmd_parse("snapshot restore 7", &c) == 0);
    CHECK(c.op == SNAPCMD_RESTORE);
    CHECK(c.arg == 7u);

    /* delete: 需要十进制 id */
    CHECK(snapcmd_parse("snapshot delete 12", &c) == 0);
    CHECK(c.op == SNAPCMD_DELETE);
    CHECK(c.arg == 12u);

    /* 非 snapshot 前缀 → 拒绝 */
    CHECK(snapcmd_parse("snap create", &c) != 0);
    CHECK(snapcmd_parse("snapshot", &c) != 0);
    CHECK(snapcmd_parse("", &c) != 0);

    /* 未知子命令 → 拒绝 */
    CHECK(snapcmd_parse("snapshot frobnicate", &c) != 0);

    /* restore/delete 缺参数或非法参数 → 拒绝 */
    CHECK(snapcmd_parse("snapshot restore", &c) != 0);
    CHECK(snapcmd_parse("snapshot restore xyz", &c) != 0);
    CHECK(snapcmd_parse("snapshot restore -1", &c) != 0);
    CHECK(snapcmd_parse("snapshot delete abc", &c) != 0);

    /* create/list 带多余参数 → 拒绝 */
    CHECK(snapcmd_parse("snapshot create 3", &c) != 0);
    CHECK(snapcmd_parse("snapshot list x", &c) != 0);

    /* 溢出保护 */
    CHECK(snapcmd_parse("snapshot restore 4294967296", &c) != 0);

    if (fails == 0) printf("ALL SNAPCMD TESTS PASS\n");
    return fails ? 1 : 0;
}
