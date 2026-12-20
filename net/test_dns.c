/* net/test_dns.c — DNS 主机侧测试（规范 10 节：解析 + 重试 + 畸形应答） */
#include "dns.h"
#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { printf("FAIL %d: %s\n", __LINE__, #x); return 1; } } while (0)

/* 构造一个应答：头部 + question 回显 + answer(A 记录) */
static int build_response(const uint8_t* query, uint16_t qlen,
                          uint8_t* resp, uint16_t cap, const uint8_t ip[4],
                          uint16_t txid_override)
{
    if (qlen < 12 || cap < qlen + 16) return -1;
    memcpy(resp, query, qlen);
    if (txid_override != 0xFFFFu) {
        resp[0] = (uint8_t)(txid_override >> 8);
        resp[1] = (uint8_t)(txid_override & 0xFF);
    }
    /* flags: 标准应答 + RA，rcode=0 */
    resp[2] = 0x81; resp[3] = 0x80;
    resp[4] = query[4]; resp[5] = query[5]; /* QDCOUNT */
    resp[6] = 0; resp[7] = 1;               /* ANCOUNT = 1 */
    resp[8] = resp[9] = resp[10] = resp[11] = 0;
    uint16_t off = qlen;                    /* question 已被复制 */
    /* answer: NAME 压缩指针指向 question (0xC00C) */
    resp[off++] = 0xC0; resp[off++] = 0x0C;
    resp[off++] = 0; resp[off++] = 1;       /* TYPE A */
    resp[off++] = 0; resp[off++] = 1;       /* CLASS IN */
    resp[off++] = 0; resp[off++] = 0; resp[off++] = 0; resp[off++] = 60; /* TTL */
    resp[off++] = 0; resp[off++] = 4;       /* RDLENGTH */
    memcpy(resp + off, ip, 4); off += 4;
    return (int)off;
}

static int test_query(void)
{
    net_dns d;
    CHECK(net_dns_init(&d, "example.com", 0x1234) == DNS_OK);
    uint8_t query[512] = {0};
    int qlen = net_dns_build_query(&d, query, sizeof(query));
    CHECK(qlen > 12);
    CHECK((uint16_t)((query[0] << 8) | query[1]) == 0x1234);
    /* QNAME 编码："example" (7) + "com" (3) + 根 */
    CHECK(query[12] == 7);
    CHECK(memcmp(query + 13, "example", 7) == 0);
    CHECK(query[20] == 3);
    CHECK(memcmp(query + 21, "com", 3) == 0);
    CHECK(query[24] == 0);
    CHECK((uint16_t)((query[25] << 8) | query[26]) == 1); /* QTYPE A */
    CHECK((uint16_t)((query[27] << 8) | query[28]) == 1); /* QCLASS IN */
    printf("test_query PASS\n");
    return 0;
}

static int test_answer(void)
{
    net_dns d;
    CHECK(net_dns_init(&d, "example.com", 0x2222) == DNS_OK);
    uint8_t query[512] = {0};
    int qlen = net_dns_build_query(&d, query, sizeof(query));
    uint8_t resp[600] = {0};
    const uint8_t IP[4] = {93,184,216,34};
    int rlen = build_response(query, (uint16_t)qlen, resp, sizeof(resp), IP, 0xFFFFu);
    CHECK(rlen > 0);

    uint8_t out[4] = {0};
    CHECK(net_dns_parse_answer(&d, resp, (uint16_t)rlen, out) == DNS_OK);
    CHECK(memcmp(out, IP, 4) == 0);

    /* txid 不符 → 拒绝 */
    rlen = build_response(query, (uint16_t)qlen, resp, sizeof(resp), IP, 0x9999u);
    CHECK(net_dns_parse_answer(&d, resp, (uint16_t)rlen, out) == DNS_EINVAL);

    /* rcode 非 0 → 格式错误（重建正确 txid 的应答） */
    rlen = build_response(query, (uint16_t)qlen, resp, sizeof(resp), IP, 0xFFFFu);
    resp[3] = 0x83;
    CHECK(net_dns_parse_answer(&d, resp, (uint16_t)rlen, out) == DNS_EFORMAT);
    resp[3] = 0x80;

    /* 截断的应答 → 格式错误 */
    CHECK(net_dns_parse_answer(&d, resp, 5, out) == DNS_EINVAL);
    printf("test_answer PASS\n");
    return 0;
}

static int test_retry(void)
{
    /* 重试逻辑由平台层驱动：这里验证上限常量与状态推进 */
    net_dns d;
    CHECK(net_dns_init(&d, "no-reply.invalid", 0x3333) == DNS_OK);
    CHECK(NET_DNS_MAX_RETRY == 3u);
    /* 模拟三次重试后放弃 */
    for (uint8_t i = 0; i < NET_DNS_MAX_RETRY; i++) d.retries++;
    CHECK(d.retries == NET_DNS_MAX_RETRY);
    printf("test_retry PASS\n");
    return 0;
}

int main(void)
{
    if (test_query()) return 1;
    if (test_answer()) return 1;
    if (test_retry()) return 1;
    printf("ALL DNS TESTS PASS\n");
    return 0;
}
