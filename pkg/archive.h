/* pkg/archive.h — 确定性归档（规范 7 节 / 15.5）
 *
 * 归档格式（简单可验证）：
 *   "MIMICRY-PKG1\n" 魔数头
 *   每条: <mode:1><pathlen:2><datalen:4><path><data>
 *   条目按路径字节序排序；mode 仅 0=普通 1=可执行；
 *   不含时间戳、所有者、符号链接、硬链接。
 */
#ifndef PKG_ARCHIVE_H
#define PKG_ARCHIVE_H

#include <stdint.h>

#define PKG_ARCHIVE_MAGIC  "MIMICRY-PKG1\n"

typedef struct {
    uint8_t  executable;
    const char* path;        /* 相对路径，不得以 / 开头，不得含 .. */
    uint32_t path_len;
    const uint8_t* data;
    uint32_t data_len;
} pkg_entry;

/* 打包：entries 需按 path 字节序升序。返回归档字节数，或负数错误。 */
int pkg_archive_build(const pkg_entry* entries, unsigned count,
                      uint8_t* out, uint32_t cap);

/* 解包到目录 root（主机目录模拟 store）。
 * 校验路径安全（15.5）、魔数、条目排序；返回 0 成功。
 * 任何非法路径/格式错误返回负数，且不写出 root 之外。 */
int pkg_archive_extract(const uint8_t* arc, uint32_t len, const char* root);

#endif /* PKG_ARCHIVE_H */
