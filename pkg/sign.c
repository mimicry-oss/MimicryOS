/* pkg/sign.c — Ed25519 签名/验证（OpenSSL 3.x EVP，规范 8.3） */
#include "sign.h"
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <stdio.h>
#include <string.h>

static EVP_PKEY* load_priv(const char* path)
{
    FILE* f = fopen(path, "rb");
    if (!f) return 0;
    EVP_PKEY* key = PEM_read_PrivateKey(f, 0, 0, 0);
    fclose(f);
    return key;
}

int pkg_keygen(uint8_t pub[PKG_PUBKEY_LEN], const char* priv_pem_path)
{
    /* 用 EVP_PKEY_CTX 显式指定 ED25519 生成密钥对 */
    EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_ED25519, 0);
    if (!ctx) return -1;
    EVP_PKEY* generated = 0;
    if (EVP_PKEY_keygen_init(ctx) <= 0 || EVP_PKEY_keygen(ctx, &generated) <= 0) {
        EVP_PKEY_CTX_free(ctx); return -1;
    }
    EVP_PKEY_CTX_free(ctx);

    /* 导出原始 32 字节公钥 */
    size_t publen = PKG_PUBKEY_LEN;
    if (EVP_PKEY_get_raw_public_key(generated, pub, &publen) <= 0 ||
        publen != PKG_PUBKEY_LEN) {
        EVP_PKEY_free(generated); return -1;
    }
    /* 写 PEM 私钥 */
    FILE* f = fopen(priv_pem_path, "wb");
    if (!f) { EVP_PKEY_free(generated); return -1; }
    int ok = PEM_write_PrivateKey(f, generated, 0, 0, 0, 0, 0);
    fclose(f);
    EVP_PKEY_free(generated);
    return ok ? 0 : -1;
}

int pkg_sign_file(const char* priv_pem_path, const void* msg, uint64_t len,
                  uint8_t sig[PKG_SIG_LEN])
{
    EVP_PKEY* key = load_priv(priv_pem_path);
    if (!key) return -1;
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    if (!ctx) { EVP_PKEY_free(key); return -1; }
    size_t siglen = PKG_SIG_LEN;
    int ok = EVP_DigestSignInit(ctx, 0, 0, 0, key) > 0 &&
             EVP_DigestSign(ctx, sig, &siglen, (const unsigned char*)msg, (size_t)len) > 0 &&
             siglen == PKG_SIG_LEN;
    EVP_MD_CTX_free(ctx);
    EVP_PKEY_free(key);
    return ok ? 0 : -1;
}

int pkg_verify(const uint8_t pub[PKG_PUBKEY_LEN], const void* msg, uint64_t len,
               const uint8_t sig[PKG_SIG_LEN])
{
    EVP_PKEY* key = EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, 0, pub, PKG_PUBKEY_LEN);
    if (!key) return -1;
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    if (!ctx) { EVP_PKEY_free(key); return -1; }
    int ok = EVP_DigestVerifyInit(ctx, 0, 0, 0, key) > 0 &&
             EVP_DigestVerify(ctx, sig, PKG_SIG_LEN,
                              (const unsigned char*)msg, (size_t)len) > 0;
    EVP_MD_CTX_free(ctx);
    EVP_PKEY_free(key);
    return ok ? 0 : -1;
}
