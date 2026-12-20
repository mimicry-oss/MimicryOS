/* pkg/gen.h — 清单防回滚与世代切换（规范 4.2 / 8.2 / 13 节）
 *
 * 清单：版本号 + 签发时间 + store 路径→SHA256 映射，经 Ed25519 签名。
 * 客户端记录已见最高版本号/签发时间于 /mimicry/state/seen，
 * 拒绝版本或时间倒退的清单（防回滚攻击）。
 * v1 无可信时间来源，不检查过期（规范 8.2）。
 */
#ifndef PKG_GEN_H
#define PKG_GEN_H

#include <stdint.h>

#define PKG_MAX_ENTRIES     64u
#define PKG_MAX_PATH        256u
#define PKG_SEEN_PATH       "/tmp/mimicry_seen.state"
#define PKG_GEN_DIR         "/tmp/mimicry_gen"
#define PKG_KEEP_GENS       5u

typedef struct {
    uint32_t version;                       /* 单调递增版本号 */
    uint64_t issued;                        /* 签发时间（Unix 秒） */
    unsigned count;                         /* 条目数 */
    struct {
        char path[PKG_MAX_PATH];            /* store 路径 */
        uint8_t sha[32];                    /* 归档 SHA-256 */
    } entries[PKG_MAX_ENTRIES];
} pkg_manifest;

/* 序列化为规范化的字节串（供签名/哈希；字段顺序固定）。 */
int pkg_manifest_serialize(const pkg_manifest* m, uint8_t* out, uint32_t cap);

/* 解析序列化清单，返回 0 成功。畸形输入返回负数，不崩溃。 */
int pkg_manifest_parse(const uint8_t* data, uint32_t len, pkg_manifest* out);

/* 读取已见最高 (version, issued)；返回 0 成功，文件不存在时返回 1。 */
int pkg_seen_load(uint32_t* version, uint64_t* issued);

/* 写入已见最高值（仅在接受新清单后调用）。 */
int pkg_seen_store(uint32_t version, uint64_t issued);

/* 检查清单是否可接收（防回滚）：
 * 返回 0 = 可接受（且调用方应随后 pkg_seen_store），
 *        非 0 = 拒绝（版本/时间低于已见最高）。 */
int pkg_manifest_acceptable(const pkg_manifest* m);

/* 写世代清单到 <dir>/<version>，并原子切换 current（规范 4.2）。 */
int pkg_generation_write(const pkg_manifest* m);

/* 回滚：把 current 切到指定世代编号。返回 0 成功。 */
int pkg_generation_rollback(uint32_t target);

/* 读取 current 指向的世代编号。 */
int pkg_generation_current(uint32_t* out);

#endif /* PKG_GEN_H */
