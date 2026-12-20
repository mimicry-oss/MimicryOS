/* pkg/hash.h — 输入寻址哈希（规范 7 节）
 *
 * store 路径哈希 = SHA-256(规范化序列化配方) 的前 160 位，
 * 以小写 base32 表示，共 32 字符。
 */
#ifndef PKG_HASH_H
#define PKG_HASH_H

#include <stdint.h>

#define PKG_HASH_B32_LEN   32u     /* 160 bit / 5 = 32 字符 */
#define PKG_SHA256_LEN     32u

/* 计算 SHA-256，输出到 32 字节缓冲。 */
void pkg_sha256(const void* data, uint64_t len, uint8_t out[32]);

/* 把 32 字节 SHA-256 的前 20 字节编码为 32 字符小写 base32（RFC 4648）。
 * out 容量须 >= 33（含结尾 NUL）。 */
void pkg_hash_base32(const uint8_t sha[32], char out[33]);

/* 一步到位：对规范化数据算出 store 哈希字符串。 */
void pkg_store_hash(const void* canonical, uint64_t len, char out[33]);

/* 恒定时间比较（规范 15.6）：长度不等返回非 0，否则逐字节比较不提前退出。 */
int pkg_ct_compare(const void* a, const void* b, uint64_t len);

#endif /* PKG_HASH_H */
