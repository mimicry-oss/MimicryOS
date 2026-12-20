/* pkg/gen.c — 清单防回滚与世代切换（规范 4.2 / 8.2 / 13） */
#include "gen.h"
#include "hash.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

/* 序列化格式（固定顺序、无空白歧义）：
 * "PKG-MANIFEST1\n" + version(4 LE) + issued(8 LE) + count(2 LE)
 * + 每条: pathlen(1) + path + sha(32)
 */
static const char MAGIC[] = "PKG-MANIFEST1\n";

int pkg_manifest_serialize(const pkg_manifest* m, uint8_t* out, uint32_t cap)
{
    if (!m || !out || m->count > PKG_MAX_ENTRIES) return -1;
    uint32_t w = 0, magic_len = (uint32_t)(sizeof(MAGIC) - 1);
    if (w + magic_len > cap) return -2;
    memcpy(out, MAGIC, magic_len); w += magic_len;
    out[w++] = (uint8_t)m->version;
    out[w++] = (uint8_t)(m->version >> 8);
    out[w++] = (uint8_t)(m->version >> 16);
    out[w++] = (uint8_t)(m->version >> 24);
    for (int i = 0; i < 8; i++) out[w++] = (uint8_t)(m->issued >> (i * 8));
    out[w++] = (uint8_t)m->count;
    out[w++] = (uint8_t)(m->count >> 8);
    for (unsigned i = 0; i < m->count; i++) {
        const char* p = m->entries[i].path;
        size_t plen = strlen(p);
        if (plen == 0 || plen > 255) return -1;
        if (w + 1 + plen + 32 > cap) return -2;
        out[w++] = (uint8_t)plen;
        memcpy(out + w, p, plen); w += (uint32_t)plen;
        memcpy(out + w, m->entries[i].sha, 32); w += 32;
    }
    return (int)w;
}

int pkg_manifest_parse(const uint8_t* data, uint32_t len, pkg_manifest* out)
{
    if (!data || !out) return -1;
    uint32_t magic_len = (uint32_t)(sizeof(MAGIC) - 1);
    if (len < magic_len || memcmp(data, MAGIC, magic_len)) return -2;
    uint32_t off = magic_len;
    if (off + 14 > len) return -2;
    uint32_t version = (uint32_t)data[off] | ((uint32_t)data[off + 1] << 8) |
                       ((uint32_t)data[off + 2] << 16) | ((uint32_t)data[off + 3] << 24);
    off += 4;
    uint64_t issued = 0;
    for (int i = 0; i < 8; i++) issued |= ((uint64_t)data[off + i]) << (i * 8);
    off += 8;
    unsigned count = (unsigned)data[off] | ((unsigned)data[off + 1] << 8);
    off += 2;
    if (count > PKG_MAX_ENTRIES) return -3;

    memset(out, 0, sizeof(*out));
    out->version = version; out->issued = issued; out->count = count;
    for (unsigned i = 0; i < count; i++) {
        if (off >= len) return -2;
        uint32_t plen = data[off++];
        if (plen == 0 || off + plen + 32 > len) return -2;
        if (plen >= PKG_MAX_PATH) return -2;
        memcpy(out->entries[i].path, data + off, plen);
        out->entries[i].path[plen] = 0;
        off += plen;
        memcpy(out->entries[i].sha, data + off, 32);
        off += 32;
    }
    return 0;
}

int pkg_seen_load(uint32_t* version, uint64_t* issued)
{
    FILE* f = fopen(PKG_SEEN_PATH, "rb");
    if (!f) return 1;
    int ok = fread(version, 4, 1, f) == 1 && fread(issued, 8, 1, f) == 1;
    fclose(f);
    return ok ? 0 : -1;
}

int pkg_seen_store(uint32_t version, uint64_t issued)
{
    FILE* f = fopen(PKG_SEEN_PATH, "wb");
    if (!f) return -1;
    int ok = fwrite(&version, 4, 1, f) == 1 && fwrite(&issued, 8, 1, f) == 1;
    fclose(f);
    return ok ? 0 : -1;
}

int pkg_manifest_acceptable(const pkg_manifest* m)
{
    uint32_t seen_v = 0; uint64_t seen_t = 0;
    int r = pkg_seen_load(&seen_v, &seen_t);
    if (r == 1) return 0;                       /* 首次：接受 */
    if (r != 0) return -1;
    /* 版本或签发时间低于已见最高 → 拒绝（规范 8.2 / 13 回滚） */
    if (m->version < seen_v || m->issued < seen_t) return -2;
    /* 相等但内容不同也不接受（防重放旧清单的变体） */
    if (m->version == seen_v && m->issued == seen_t) return -3;
    return 0;
}

static int file_write(const char* path, const uint8_t* data, uint32_t len)
{
    FILE* f = fopen(path, "wb");
    if (!f) return -1;
    int ok = fwrite(data, 1, len, f) == len;
    fclose(f);
    return ok ? 0 : -1;
}

int pkg_generation_write(const pkg_manifest* m)
{
    if (!m) return -1;
    if (mkdir(PKG_GEN_DIR, 0755) != 0) {
        /* 目录已存在时忽略 */
    }
    uint8_t buf[8192];
    int n = pkg_manifest_serialize(m, buf, sizeof(buf));
    if (n < 0) return -1;
    char path[512];
    snprintf(path, sizeof(path), "%s/%u", PKG_GEN_DIR, m->version);
    if (file_write(path, buf, (uint32_t)n) != 0) return -1;

    /* 原子切换 current：先写临时文件再 rename（规范 4.2） */
    char tmp[512], cur[512];
    snprintf(tmp, sizeof(tmp), "%s/current.tmp", PKG_GEN_DIR);
    snprintf(cur, sizeof(cur), "%s/current", PKG_GEN_DIR);
    char vbuf[32];
    int vlen = snprintf(vbuf, sizeof(vbuf), "%u\n", m->version);
    if (file_write(tmp, (const uint8_t*)vbuf, (uint32_t)vlen) != 0) return -1;
    if (rename(tmp, cur) != 0) return -1;
    return 0;
}

int pkg_generation_rollback(uint32_t target)
{
    char path[512], tmp[512], cur[512];
    snprintf(path, sizeof(path), "%s/%u", PKG_GEN_DIR, target);
    FILE* f = fopen(path, "rb");
    if (!f) return -1;             /* 目标世代不存在 */
    fclose(f);
    snprintf(tmp, sizeof(tmp), "%s/current.tmp", PKG_GEN_DIR);
    snprintf(cur, sizeof(cur), "%s/current", PKG_GEN_DIR);
    char vbuf[32];
    int vlen = snprintf(vbuf, sizeof(vbuf), "%u\n", target);
    if (file_write(tmp, (const uint8_t*)vbuf, (uint32_t)vlen) != 0) return -1;
    if (rename(tmp, cur) != 0) return -1;
    return 0;
}

int pkg_generation_current(uint32_t* out)
{
    char cur[512];
    snprintf(cur, sizeof(cur), "%s/current", PKG_GEN_DIR);
    FILE* f = fopen(cur, "rb");
    if (!f) return -1;
    unsigned v = 0;
    int ok = fscanf(f, "%u", &v) == 1;
    fclose(f);
    if (!ok) return -2;
    *out = (uint32_t)v;
    return 0;
}
