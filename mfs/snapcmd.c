/* snapcmd.c — snapshot shell 命令解析（纯逻辑，主机可测） */
#include "snapcmd.h"
#include <string.h>

static int is_space(char ch)
{
    return ch == ' ' || ch == '\t';
}

/* 跳过行首空白，返回首个非空白位置 */
static const char* skip_sp(const char* p)
{
    while (is_space(*p)) p++;
    return p;
}

/* 取一个 token 到 buf（最多 cap-1 字节），返回 token 后的位置；
 * 无 token 返回原位置。 */
static const char* token(const char* p, char* buf, unsigned cap)
{
    unsigned n = 0;
    p = skip_sp(p);
    while (*p && !is_space(*p)) {
        if (n + 1 < cap) buf[n++] = *p;
        p++;
    }
    buf[n] = '\0';
    return p;
}

/* 严格十进制解析到 uint32，拒绝空串/负号/非数字/超出 32 位 */
static int parse_u32(const char* s, uint32_t* out)
{
    uint64_t v = 0;
    if (!*s) return -1;
    while (*s) {
        if (*s < '0' || *s > '9') return -1;
        v = v * 10u + (uint64_t)(*s - '0');
        if (v > 0xFFFFFFFFu) return -1;
        s++;
    }
    *out = (uint32_t)v;
    return 0;
}

int snapcmd_parse(const char* line, struct snapcmd* c)
{
    char sub[24];
    char arg[24];
    const char* p;
    uint32_t id = 0;

    if (!line || !c) return -1;
    c->op = 0;
    c->arg = 0;

    p = token(line, sub, sizeof(sub));
    if (strcmp(sub, "snapshot") != 0) return -1;

    p = token(p, sub, sizeof(sub));
    if (!*sub) return -1;

    if (strcmp(sub, "create") == 0) c->op = SNAPCMD_CREATE;
    else if (strcmp(sub, "list") == 0) c->op = SNAPCMD_LIST;
    else if (strcmp(sub, "restore") == 0) c->op = SNAPCMD_RESTORE;
    else if (strcmp(sub, "delete") == 0) c->op = SNAPCMD_DELETE;
    else return -1;

    /* create/list 不接受参数；restore/delete 必须恰好一个参数 */
    p = token(p, arg, sizeof(arg));
    if (c->op == SNAPCMD_CREATE || c->op == SNAPCMD_LIST) {
        if (*arg) return -1;
        return 0;
    }
    if (!*arg || parse_u32(arg, &id) != 0) return -1;
    /* 参数之后不得再有额外 token */
    if (*token(p, arg, sizeof(arg))) return -1;
    c->arg = id;
    return 0;
}
