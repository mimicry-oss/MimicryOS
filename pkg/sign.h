/* pkg/sign.h — Ed25519 签名与验证（规范 8.3 / 13 节）
 *
 * 主机侧工具用 OpenSSL 3.x 的 EVP_PKEY_ED25519 M0 实现。
 * 私钥只在主机侧测试工具里生成（规范 15.7：私钥不进入 MimicryOS）。
 */
#ifndef PKG_SIGN_H
#define PKG_SIGN_H

#include <stdint.h>

#define PKG_SIG_LEN      64u
#define PKG_PUBKEY_LEN   32u

/* 生成 Ed25519 密钥对，输出 32 字节公钥和 PEM 私钥文件。
 * 仅用于主机侧测试/工具，返回 0 成功。 */
int pkg_keygen(uint8_t pub[PKG_PUBKEY_LEN], const char* priv_pem_path);

/* 从 PEM 文件读入私钥，对 msg 签名，输出 64 字节签名。 */
int pkg_sign_file(const char* priv_pem_path, const void* msg, uint64_t len,
                  uint8_t sig[PKG_SIG_LEN]);

/* 用 32 字节公钥验证签名。返回 0 = 有效，非 0 = 无效。 */
int pkg_verify(const uint8_t pub[PKG_PUBKEY_LEN], const void* msg, uint64_t len,
               const uint8_t sig[PKG_SIG_LEN]);

#endif /* PKG_SIGN_H */
