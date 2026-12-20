/* pkg/test_gen.c — 清单防回滚与世代切换测试（规范 8.2 / 13） */
#include "gen.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define CHECK(x) do { if (!(x)) { printf("FAIL %d: %s\n", __LINE__, #x); return 1; } } while (0)

static pkg_manifest make_manifest(uint32_t v, uint64_t t)
{
    pkg_manifest m;
    memset(&m, 0, sizeof(m));
    m.version = v; m.issued = t; m.count = 1;
    strcpy(m.entries[0].path, "/store/abc-hello");
    memset(m.entries[0].sha, 0xAB, 32);
    return m;
}

static int test_serialize_parse(void)
{
    pkg_manifest m = make_manifest(7, 1000);
    uint8_t buf[4096];
    int n = pkg_manifest_serialize(&m, buf, sizeof(buf));
    CHECK(n > 0);
    pkg_manifest out;
    CHECK(pkg_manifest_parse(buf, (uint32_t)n, &out) == 0);
    CHECK(out.version == 7 && out.issued == 1000 && out.count == 1);
    CHECK(strcmp(out.entries[0].path, "/store/abc-hello") == 0);
    CHECK(memcmp(out.entries[0].sha, m.entries[0].sha, 32) == 0);

    /* 确定性：同清单序列化两次一致 */
    uint8_t buf2[4096];
    int n2 = pkg_manifest_serialize(&m, buf2, sizeof(buf2));
    CHECK(n == n2 && memcmp(buf, buf2, (size_t)n) == 0);

    /* 截断的清单被拒绝 */
    CHECK(pkg_manifest_parse(buf, 10, &out) == -2);
    printf("test_serialize_parse PASS\n");
    return 0;
}

static int test_rollback(void)
{
    if (system("rm -rf /tmp/mimicry_gen /tmp/mimicry_seen.state") != 0) return 1;

    /* 首次清单：接受 */
    pkg_manifest m1 = make_manifest(1, 1000);
    CHECK(pkg_manifest_acceptable(&m1) == 0);
    CHECK(pkg_seen_store(m1.version, m1.issued) == 0);

    /* 版本倒退：拒绝 */
    pkg_manifest m0 = make_manifest(0, 2000);
    CHECK(pkg_manifest_acceptable(&m0) != 0);
    /* 时间倒退：拒绝 */
    pkg_manifest m2 = make_manifest(2, 500);
    CHECK(pkg_manifest_acceptable(&m2) != 0);
    /* 完全相同：拒绝（防重放） */
    CHECK(pkg_manifest_acceptable(&m1) != 0);
    /* 更新的清单：接受 */
    pkg_manifest m3 = make_manifest(3, 2000);
    CHECK(pkg_manifest_acceptable(&m3) == 0);
    CHECK(pkg_seen_store(m3.version, m3.issued) == 0);
    printf("test_rollback PASS\n");
    return 0;
}

static int test_generation(void)
{
    if (system("rm -rf /tmp/mimicry_gen") != 0) return 1;
    pkg_manifest m1 = make_manifest(1, 1000);
    pkg_manifest m2 = make_manifest(2, 2000);
    CHECK(pkg_generation_write(&m1) == 0);
    uint32_t cur = 0;
    CHECK(pkg_generation_current(&cur) == 0 && cur == 1);
    CHECK(pkg_generation_write(&m2) == 0);
    CHECK(pkg_generation_current(&cur) == 0 && cur == 2);
    /* 回滚到世代 1 */
    CHECK(pkg_generation_rollback(1) == 0);
    CHECK(pkg_generation_current(&cur) == 0 && cur == 1);
    /* 回滚到不存在的世代：拒绝 */
    CHECK(pkg_generation_rollback(99) != 0);
    CHECK(pkg_generation_current(&cur) == 0 && cur == 1);
    printf("test_generation PASS\n");
    return 0;
}

int main(void)
{
    if (test_serialize_parse()) return 1;
    if (test_rollback()) return 1;
    if (test_generation()) return 1;
    printf("ALL GEN TESTS PASS\n");
    return 0;
}
