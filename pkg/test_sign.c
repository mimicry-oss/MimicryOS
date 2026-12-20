/* pkg/test_sign.c — Ed25519 签名验证测试（规范 8.3 / 13 节） */
#include "sign.h"
#include "hash.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define CHECK(x) do { if (!(x)) { printf("FAIL %d: %s\n", __LINE__, #x); return 1; } } while (0)

static const char* PRIV = "/tmp/pkg_test_sign.pem";

static int test_sign_verify(void)
{
    uint8_t pub[PKG_PUBKEY_LEN];
    CHECK(pkg_keygen(pub, PRIV) == 0);

    const char manifest[] = "manifest-v1: /store/abc-hello sha256:deadbeef";
    uint8_t sig[PKG_SIG_LEN];
    CHECK(pkg_sign_file(PRIV, manifest, strlen(manifest), sig) == 0);
    CHECK(pkg_verify(pub, manifest, strlen(manifest), sig) == 0);

    /* 篡改消息 → 拒绝（规范 13 节签名） */
    char tampered[sizeof(manifest)];
    memcpy(tampered, manifest, sizeof(manifest));
    tampered[20] ^= 1;
    CHECK(pkg_verify(pub, tampered, strlen(tampered), sig) != 0);

    /* 篡改签名一个比特 → 拒绝 */
    uint8_t badsig[PKG_SIG_LEN];
    memcpy(badsig, sig, PKG_SIG_LEN);
    badsig[0] ^= 1;
    CHECK(pkg_verify(pub, manifest, strlen(manifest), badsig) != 0);

    /* 用另一个密钥的公钥验证 → 拒绝（多仓库隔离，规范 8.6） */
    uint8_t pub2[PKG_PUBKEY_LEN];
    CHECK(pkg_keygen(pub2, "/tmp/pkg_test_sign2.pem") == 0);
    CHECK(memcmp(pub, pub2, PKG_PUBKEY_LEN) != 0);
    CHECK(pkg_verify(pub2, manifest, strlen(manifest), sig) != 0);

    printf("test_sign_verify PASS\n");
    return 0;
}

int main(void)
{
    if (test_sign_verify()) return 1;
    printf("ALL SIGN TESTS PASS\n");
    return 0;
}
