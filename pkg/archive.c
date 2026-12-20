/* pkg/archive.c — 确定性归档（规范 7 节 / 15.5） */
#include "archive.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int path_safe(const char* p, uint32_t len)
{
    if (len == 0 || p[0] == '/') return 0;          /* 绝对路径拒绝 */
    for (uint32_t i = 0; i < len; i++) {
        if (p[i] == '\\') return 0;
    }
    /* 任一路径分量不得为 ".." */
    uint32_t start = 0;
    for (uint32_t i = 0; i <= len; i++) {
        if (i == len || p[i] == '/') {
            if (i - start == 2 && p[start] == '.' && p[start + 1] == '.') return 0;
            start = i + 1;
        }
    }
    return 1;
}

int pkg_archive_build(const pkg_entry* entries, unsigned count,
                      uint8_t* out, uint32_t cap)
{
    if (!entries || !out) return -1;
    const uint8_t magic[] = PKG_ARCHIVE_MAGIC;
    uint32_t magic_len = (uint32_t)(sizeof(magic) - 1);
    uint32_t w = 0;
    if (w + magic_len > cap) return -2;
    memcpy(out, magic, magic_len); w += magic_len;

    for (unsigned i = 0; i < count; i++) {
        const pkg_entry* e = &entries[i];
        if (!path_safe(e->path, e->path_len)) return -3;
        /* 排序校验 */
        if (i > 0 && strcmp(entries[i - 1].path, e->path) >= 0) return -4;
        uint32_t need = 1 + 2 + 4 + e->path_len + e->data_len;
        if (w + need > cap) return -2;
        out[w++] = e->executable ? 1 : 0;
        out[w++] = (uint8_t)(e->path_len >> 8);
        out[w++] = (uint8_t)(e->path_len & 0xFF);
        out[w++] = (uint8_t)(e->data_len >> 24);
        out[w++] = (uint8_t)(e->data_len >> 16);
        out[w++] = (uint8_t)(e->data_len >> 8);
        out[w++] = (uint8_t)(e->data_len & 0xFF);
        memcpy(out + w, e->path, e->path_len); w += e->path_len;
        if (e->data_len) memcpy(out + w, e->data, e->data_len);
        w += e->data_len;
    }
    return (int)w;
}

static int write_file(const char* root, const char* rel, uint32_t rel_len,
                      const uint8_t* data, uint32_t len, int exec)
{
    size_t rootlen = strlen(root);
    size_t need = rootlen + 1 + rel_len + 1;
    char* full = (char*)malloc(need);
    if (!full) return -1;
    memcpy(full, root, rootlen);
    full[rootlen] = '/';
    memcpy(full + rootlen + 1, rel, rel_len);
    full[need - 1] = 0;

    /* 逐级建目录 */
    char* p = full + rootlen + 1;
    for (char* q = p; *q; q++) {
        if (*q == '/') { *q = 0; mkdir(full, 0755); *q = '/'; }
    }
    FILE* f = fopen(full, "wb");
    if (!f) { free(full); return -1; }
    if (len && fwrite(data, 1, len, f) != len) { fclose(f); free(full); return -1; }
    fclose(f);
    if (exec) chmod(full, 0755);
    else chmod(full, 0644);
    free(full);
    return 0;
}

int pkg_archive_extract(const uint8_t* arc, uint32_t len, const char* root)
{
    if (!arc || !root) return -1;
    const uint8_t magic[] = PKG_ARCHIVE_MAGIC;
    uint32_t magic_len = (uint32_t)(sizeof(magic) - 1);
    if (len < magic_len || memcmp(arc, magic, magic_len)) return -2;

    uint32_t off = magic_len;
    char prev_path[1024] = {0};
    uint32_t prev_len = 0;
    int have_prev = 0;
    while (off < len) {
        if (off + 7 > len) return -2;
        uint8_t exec = arc[off++];
        uint32_t plen = ((uint32_t)arc[off] << 8) | arc[off + 1]; off += 2;
        uint32_t dlen = ((uint32_t)arc[off] << 24) | ((uint32_t)arc[off + 1] << 16) |
                        ((uint32_t)arc[off + 2] << 8) | arc[off + 3]; off += 4;
        if (plen == 0 || plen > 1023 || off + plen + dlen > len) return -2;
        const char* path = (const char*)(arc + off);
        if (!path_safe(path, plen)) return -3;     /* 15.5：路径不得越界 */
        if (have_prev && strcmp(prev_path, path) >= 0) return -4; /* 排序校验 */
        if (plen > sizeof(prev_path) - 1) return -2;
        memcpy(prev_path, path, plen); prev_path[plen] = 0;
        prev_len = plen; have_prev = 1;
        if (write_file(root, path, plen, arc + off + plen, dlen, exec) != 0) return -5;
        off = (uint32_t)(off + plen + dlen);
    }
    (void)prev_len;
    return 0;
}
