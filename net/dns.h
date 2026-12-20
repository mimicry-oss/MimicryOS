/* net/dns.h — DNS A 记录客户端（规范 5.1 / 10 节）
 * 通过 UDP 查询；请求编号随机；服务器不应答时按次数重试后超时。
 */
#ifndef NET_DNS_H
#define NET_DNS_H

#include <stdint.h>

#define NET_DNS_PORT        53u
#define NET_DNS_MAX_NAME    253u
#define NET_DNS_MAX_RETRY   3u
#define NET_DNS_MAX_ANS     8u

/* DNS 错误码 */
#define DNS_OK            0
#define DNS_EINVAL       (-1)
#define DNS_ETIMEOUT     (-2)
#define DNS_EFORMAT      (-3)

/* DNS 客户端状态 */
typedef struct {
    uint16_t txid;                       /* 随机请求编号 */
    uint8_t  name[NET_DNS_MAX_NAME + 1];
    uint8_t  name_len;
    uint8_t  retries;
    uint8_t  done;
} net_dns;

/* 初始化：name 为点分主机名，txid 由平台随机源提供。 */
int net_dns_init(net_dns* d, const char* name, uint16_t txid);

/* 构造 DNS 查询报文（标准 A 记录查询），写入 out，返回长度。 */
int net_dns_build_query(const net_dns* d, uint8_t* out, uint16_t cap);

/* 解析应答：成功返回 A 记录的 IPv4 地址（网络序写入 out_ip），
 * 返回 DNS_OK；格式错误 DNS_EFORMAT；txid 不符返回 DNS_EINVAL。
 * 只取第一个 A 记录。 */
int net_dns_parse_answer(const net_dns* d, const uint8_t* resp, uint16_t len,
                         uint8_t out_ip[4]);

#endif /* NET_DNS_H */
