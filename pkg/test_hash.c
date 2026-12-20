/* pkg/test_hash.c — 哈希与输入寻址测试（规范 7 节 / 15.6） */
#include "hash.h"
#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { printf("FAIL %d: %s\n", __LINE__, #x); return 1; } } while (0)

static int test_sha256(void)
{
    /* 标准向量：SHA256("abc") */
    uint8_t d[32];
    pkg_sha256("abc", 3, d);
    static const uint8_t want[32] = {
        0xba,0x78,0x16,0xbf,0x8f,0x01,0xcf,0xea,0x41,0x41,0x40,0xde,0x5d,0xae,0x22,0x23,
        0xb0,0x03,0x61,0xa3,0x96,0x17,0x7a,0x9c,0xb4,0x10,0xff,0x61,0xf2,0x00,0x15,0xad
    };
    CHECK(memcmp(d, want, 32) == 0);
    /* 空串 */
    pkg_sha256("", 0, d);
    static const uint8_t want_empty[32] = {
        0xe3,0xb0,0xc4,0x42,0x98,0xfc,0x1c,0x14,0x9a,0xfb,0xf4,0xc8,0x99,0x6f,0xb9,0x24,
        0x27,0xae,0x41,0xe4,0x64,0x9b,0x93,0x4c,0xa4,0x95,0x99,0x1b,0x78,0x52,0xb8,0x55
    };
    CHECK(memcmp(d, want_empty, 32) == 0);
    printf("test_sha256 PASS\n");
    return 0;
}

static int test_base32(void)
{
    /* SHA256("abc") 前 20 字节的 base32：可用 OpenSSL 交叉验证手算结果 */
    uint8_t d[32];
    pkg_sha256("abc", 3, d);
    char b32[33];
    pkg_hash_base32(d, b32);
    CHECK(strlen(b32) == 32);
    /* 只允许 a-z2-7 */
    for (unsigned i = 0; i < 32; i++)
        CHECK((b32[i] >= 'a' && b32[i] <= 'z') || (b32[i] >= '2' && b32[i] <= '7'));
    /* 确定性 */
    char b322[33];
    pkg_hash_base32(d, b322);
    CHECK(memcmp(b32, b322, 33) == 0);
    printf("test_base32 PASS: %s\n", b32);
    return 0;
}

static int test_store_hash(void)
{
    char h1[33], h2[33];
    pkg_store_hash("recipe-v1", 9, h1);
    pkg_store_hash("recipe-v1", 9, h2);
    CHECK(strcmp(h1, h2) == 0);
    CHECK(strlen(h1) == 32);
    char h3[33];
    pkg_store_hash("recipe-v2", 9, h3);
    CHECK(strcmp(h1, h3) != 0);   /* 不同配方不同哈希 */
    printf("test_store_hash PASS\n");
    return 0;
}

static int test_ct_compare(void)
{
    char a[32] = "abcdefghijklmnopqrstuvwxyz234567";
    char b[32];
    memcpy(b, a, 32);
    CHECK(pkg_ct_compare(a, b, 32) == 0);
    b[31] ^= 1;
    CHECK(pkg_ct_compare(a, b, 32) != 0);
    b[31] ^= 1;
    b[0] ^= 1;
    CHECK(pkg_ct_compare(a, b, 32) != 0);
    printf("test_ct_compare PASS\n");
    return 0;
}

int main(void)
{
    if (test_sha256()) return 1;
    if (test_base32()) return 1;
    if (test_store_hash()) return 1;
    if (test_ct_compare()) return 1;
    printf("ALL HASH TESTS PASS\n");
    return 0;
}
