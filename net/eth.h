/* net/eth.h — 以太网 II / ARP / IPv4 / ICMP / UDP 头与常量
 *
 * 依据：规范 5.1（协议范围）、6（资源上限）、7（安全红线）。
 * 所有网络字节序字段在结构体里用 uint16_t/uint32_t 原样存储，
 * 收发时统一用 htons/ntohs 转换；本机测试用主机序常量。
 */
#ifndef NET_ETH_H
#define NET_ETH_H

#include <stdint.h>

/* 字节序转换：本模块自持，主机侧与 Ring3 侧都不依赖 arpa/inet.h。
 * 用运行时检测字节序，编译期无需知道目标大小端。 */
static inline uint16_t net_htons(uint16_t x)
{
    const uint16_t one = 1;
    if (*(const uint8_t*)&one) return (uint16_t)((x << 8) | (x >> 8));
    return x;
}
static inline uint16_t net_ntohs(uint16_t x) { return net_htons(x); }
static inline uint32_t net_htonl(uint32_t x)
{
    const uint16_t one = 1;
    if (*(const uint8_t*)&one)
        return ((x & 0xFFu) << 24) | ((x & 0xFF00u) << 8) |
               ((x >> 8) & 0xFF00u) | ((x >> 24) & 0xFFu);
    return x;
}
static inline uint32_t net_ntohl(uint32_t x) { return net_htonl(x); }

#define htons net_htons
#define ntohs net_ntohs
#define htonl net_htonl
#define ntohl net_ntohl

#define NET_ETH_ADDR_LEN   6u
#define NET_ETH_TYPE_IPV4  0x0800u
#define NET_ETH_TYPE_ARP   0x0806u
#define NET_IPV4_LEN       4u
#define NET_MTU            1500u
#define NET_MAX_FRAME      1514u
#define NET_MIN_FRAME      60u

/* 以太网 II 头：14 字节 */
typedef struct __attribute__((packed)) {
    uint8_t  dst[NET_ETH_ADDR_LEN];
    uint8_t  src[NET_ETH_ADDR_LEN];
    uint16_t type;
} net_eth;

/* ARP：28 字节（不含以太网头） */
typedef struct __attribute__((packed)) {
    uint16_t htype;
    uint16_t ptype;
    uint8_t  hlen;
    uint8_t  plen;
    uint16_t op;
    uint8_t  sha[NET_ETH_ADDR_LEN];
    uint8_t  spa[NET_IPV4_LEN];
    uint8_t  tha[NET_ETH_ADDR_LEN];
    uint8_t  tpa[NET_IPV4_LEN];
} net_arp;

#define NET_ARP_HTYPE_ETH  1u
#define NET_ARP_OP_REQ     1u
#define NET_ARP_OP_REPLY   2u

/* IPv4 头：20 字节（无选项） */
typedef struct __attribute__((packed)) {
    uint8_t  ver_ihl;
    uint8_t  dscp_ecn;
    uint16_t total_len;
    uint16_t id;
    uint16_t frag_off;
    uint8_t  ttl;
    uint8_t  proto;
    uint16_t hdr_csum;
    uint8_t  src[NET_IPV4_LEN];
    uint8_t  dst[NET_IPV4_LEN];
} net_ipv4;

#define NET_IPV4_VER        0x40u
#define NET_IPV4_IHL_5      0x05u
#define NET_IPV4_FRAG_MASK  0x1FFFu   /* 分片偏移位 */
#define NET_IPV4_FRAG_MF    0x2000u   /* 更多分片位 */
#define NET_PROTO_ICMP      1u
#define NET_PROTO_TCP       6u
#define NET_PROTO_UDP       17u

/* ICMP 头：8 字节 */
typedef struct __attribute__((packed)) {
    uint8_t  type;
    uint8_t  code;
    uint16_t csum;
    uint32_t rest;
} net_icmp;

#define NET_ICMP_ECHO_REQ   8u
#define NET_ICMP_ECHO_REPLY 0u

/* UDP 头：8 字节 */
typedef struct __attribute__((packed)) {
    uint16_t sport;
    uint16_t dport;
    uint16_t len;
    uint16_t csum;
} net_udp;

/* 校验和：RFC 1071，对 16 位对齐的 buf 求和取反。 */
uint16_t net_csum(const void* buf, unsigned len);

/* IPv4 伪头校验和（TCP/UDP 用）：src/dst 各 4 字节，proto + len。 */
uint16_t net_pseudo_csum(const uint8_t* src, const uint8_t* dst,
                         uint8_t proto, uint16_t len, const void* payload);

/* 以太网 */
uint16_t net_eth_parse(const uint8_t* frame, uint16_t len);
/* ARP */
int net_arp_parse(const uint8_t* frame, uint16_t len,
                  uint8_t* out_sha, uint8_t* out_spa,
                  uint8_t* out_tha, uint8_t* out_tpa, uint16_t* out_op);
int net_arp_build_reply(uint8_t* frame, uint16_t cap,
                        const uint8_t* my_mac, const uint8_t* my_ip,
                        const uint8_t* req_sha, const uint8_t* req_spa);
int net_arp_build_request(uint8_t* frame, uint16_t cap,
                          const uint8_t* my_mac, const uint8_t* my_ip,
                          const uint8_t* target_ip);
/* IPv4 */
int net_ipv4_parse(const uint8_t* frame, uint16_t len,
                   uint8_t* out_proto, uint8_t* out_src, uint8_t* out_dst,
                   uint16_t* out_payload_off, uint16_t* out_payload_len);
void net_ipv4_build(uint8_t* frame, const uint8_t* src, const uint8_t* dst,
                    uint8_t proto, uint16_t payload_len);
/* ICMP */
int net_icmp_build_echo_reply(uint8_t* frame, uint16_t cap,
                              uint16_t req_off, uint16_t req_len);
int net_icmp_build_echo_request(uint8_t* frame, uint16_t cap,
                                uint16_t icmp_off, uint16_t payload_len,
                                uint8_t pattern);
/* UDP */
void net_udp_build(uint8_t* frame, const uint8_t* src_ip, const uint8_t* dst_ip,
                   uint16_t sport, uint16_t dport,
                   const void* payload, uint16_t payload_len);
int net_udp_parse(const uint8_t* frame, uint16_t payload_off, uint16_t payload_len,
                  uint16_t* out_sport, uint16_t* out_dport,
                  uint16_t* out_data_off, uint16_t* out_data_len);

#endif /* NET_ETH_H */
