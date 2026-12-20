/* net/dns.c — DNS A 记录客户端（规范 5.1 / 10 节） */
#include "dns.h"
#include <string.h>

int net_dns_init(net_dns* d, const char* name, uint16_t txid)
{
    if (!d || !name) return DNS_EINVAL;
    memset(d, 0, sizeof(*d));
    size_t n = strlen(name);
    if (n == 0 || n > NET_DNS_MAX_NAME) return DNS_EINVAL;
    memcpy(d->name, name, n);
    d->name_len = (uint8_t)n;
    d->txid = txid;
    return DNS_OK;
}

/* 把 "a.b.c" 编码成 DNS 标签序列 */
static uint16_t encode_name(const char* name, uint8_t len, uint8_t* out, uint16_t cap)
{
    uint16_t w = 0;
    const uint8_t* p = (const uint8_t*)name;
    uint16_t i = 0;
    while (i < len) {
        uint16_t start = i;
        while (i < len && p[i] != '.') i++;
        uint16_t lab = (uint16_t)(i - start);
        if (lab == 0 || lab > 63) return 0;
        if (w + 1 + lab + 1 > cap) return 0;
        out[w++] = (uint8_t)lab;
        memcpy(out + w, p + start, lab);
        w = (uint16_t)(w + lab);
        if (i < len && p[i] == '.') i++;
    }
    if (w + 1 > cap) return 0;
    out[w++] = 0; /* 根标签 */
    return w;
}

int net_dns_build_query(const net_dns* d, uint8_t* out, uint16_t cap)
{
    if (!d || !out) return DNS_EINVAL;
    /* 头 12 字节 + QNAME + QTYPE(2) + QCLASS(2) */
    uint16_t need = 12 + d->name_len + 2 + 6;
    if (need > cap) return DNS_EINVAL;

    out[0] = (uint8_t)(d->txid >> 8);
    out[1] = (uint8_t)(d->txid & 0xFF);
    /* flags: 标准查询，期望递归（RD=1） */
    out[2] = 0x01; out[3] = 0x00;
    out[4] = 0; out[5] = 1;  /* QDCOUNT=1 */
    out[6] = out[7] = out[8] = out[9] = out[10] = out[11] = 0;

    uint8_t* qname = out + 12;
    uint16_t nlen = encode_name((const char*)d->name, d->name_len, qname,
                                (uint16_t)(cap - 12));
    if (nlen == 0) return DNS_EINVAL;
    uint16_t off = (uint16_t)(12 + nlen);
    out[off++] = 0; out[off++] = 1;  /* QTYPE = A */
    out[off++] = 0; out[off++] = 1;  /* QCLASS = IN */
    return (int)off;
}

/* 跳过应答里的一个域名（支持压缩指针），返回跳过的字节数，0 = 出错。
 * 压缩指针跟随次数受限，防循环（规范 7 安全红线）。 */
static uint16_t skip_name(const uint8_t* resp, uint16_t len, uint16_t off, int depth)
{
    if (depth > 8 || off >= len) return 0;
    uint16_t start = off;
    for (;;) {
        if (off >= len) return 0;
        uint8_t l = resp[off];
        if ((l & 0xC0) == 0xC0) {
            if (off + 1 >= len) return 0;
            off += 2;
            return (uint16_t)(off - start);
        }
        if (l == 0) { off++; return (uint16_t)(off - start); }
        if (l > 63) return 0;
        off = (uint16_t)(off + 1 + l);
        if (off > len) return 0;
    }
}

int net_dns_parse_answer(const net_dns* d, const uint8_t* resp, uint16_t len,
                         uint8_t out_ip[4])
{
    if (!d || !resp || !out_ip || len < 12) return DNS_EINVAL;
    uint16_t txid = (uint16_t)((resp[0] << 8) | resp[1]);
    if (txid != d->txid) return DNS_EINVAL;
    uint16_t flags = (uint16_t)((resp[2] << 8) | resp[3]);
    if (flags & 0x000Fu) return DNS_EFORMAT;      /* rcode 非 0：格式/服务器错误 */
    uint16_t qd = (uint16_t)((resp[4] << 8) | resp[5]);
    uint16_t an = (uint16_t)((resp[6] << 8) | resp[7]);
    if (qd == 0 || an == 0) return DNS_EFORMAT;

    uint16_t off = 12;
    /* 跳过 Question 段 */
    for (uint16_t i = 0; i < qd; i++) {
        uint16_t n = skip_name(resp, len, off, 0);
        if (n == 0) return DNS_EFORMAT;
        off = (uint16_t)(off + n + 4);
        if (off > len) return DNS_EFORMAT;
    }
    /* 遍历 Answer 段，取第一个 A 记录 */
    for (uint16_t i = 0; i < an; i++) {
        uint16_t n = skip_name(resp, len, off, 0);
        if (n == 0) return DNS_EFORMAT;
        off = (uint16_t)(off + n);
        if (off + 10 > len) return DNS_EFORMAT;
        uint16_t type = (uint16_t)((resp[off] << 8) | resp[off + 1]);
        uint16_t cls  = (uint16_t)((resp[off + 2] << 8) | resp[off + 3]);
        uint32_t ttl  = ((uint32_t)resp[off + 4] << 24) |
                        ((uint32_t)resp[off + 5] << 16) |
                        ((uint32_t)resp[off + 6] << 8) | resp[off + 7];
        uint16_t rdlen = (uint16_t)((resp[off + 8] << 8) | resp[off + 9]);
        off = (uint16_t)(off + 10);
        (void)ttl;
        if (type == 1 && cls == 1 && rdlen == 4 && off + 4 <= len) {
            memcpy(out_ip, resp + off, 4);
            return DNS_OK;
        }
        off = (uint16_t)(off + rdlen);
        if (off > len) return DNS_EFORMAT;
    }
    return DNS_EFORMAT; /* 没有 A 记录 */
}
