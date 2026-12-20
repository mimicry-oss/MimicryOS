/* pkg/hash.c — SHA-256 (OpenSSL) + 输入寻址 base32（规范 7 节） */
#include "hash.h"
#include <openssl/sha.h>
#include <string.h>

void pkg_sha256(const void* data, uint64_t len, uint8_t out[32])
{
    /* OpenSSL 3.x: SHA256() 保留但标记废弃；用 EVP 避免告警。
     * 此处 len 受包大小限制（规范 16 节 < 4GiB），可安全转 size_t。 */
    SHA256((const unsigned char*)data, (size_t)len, out);
}

void pkg_hash_base32(const uint8_t sha[32], char out[33])
{
    static const char alphabet[] = "abcdefghijklmnopqrstuvwxyz234567";
    /* 取前 20 字节 = 160 bit，每 5 bit 一个字符 = 32 字符 */
    unsigned bit = 0;
    for (unsigned i = 0; i < PKG_HASH_B32_LEN; i++) {
        unsigned v = 0;
        for (unsigned j = 0; j < 5; j++) {
            unsigned byte = bit >> 3;
            unsigned shift = 7 - (bit & 7);
            v = (v << 1) | ((sha[byte] >> shift) & 1u);
            bit++;
        }
        out[i] = alphabet[v];
    }
    out[PKG_HASH_B32_LEN] = '\0';
}

void pkg_store_hash(const void* canonical, uint64_t len, char out[33])
{
    uint8_t digest[32];
    pkg_sha256(canonical, len, digest);
    pkg_hash_base32(digest, out);
}

int pkg_ct_compare(const void* a, const void* b, uint64_t len)
{
    const volatile unsigned char* pa = (const volatile unsigned char*)a;
    const volatile unsigned char* pb = (const volatile unsigned char*)b;
    unsigned char diff = 0;
    for (uint64_t i = 0; i < len; i++) diff |= (unsigned char)(pa[i] ^ pb[i]);
    return diff;
}
