/* net/eth.c — 以太网/ARP/IPv4/ICMP/UDP 解析与构造（规范 5.1） */
#include "eth.h"
#include <string.h>

uint16_t net_csum(const void* buf, unsigned len)
{
    const uint8_t* p = (const uint8_t*)buf;
    uint32_t sum = 0;
    while (len > 1u) {
        sum += ((uint16_t)p[0] << 8) | p[1];
        p += 2; len -= 2;
    }
    if (len) sum += (uint16_t)p[0] << 8;
    while (sum >> 16) sum = (sum & 0xFFFFu) + (sum >> 16);
    return (uint16_t)~sum;
}

uint16_t net_pseudo_csum(const uint8_t* src, const uint8_t* dst,
                         uint8_t proto, uint16_t len, const void* payload)
{
    uint32_t sum = 0;
    unsigned i;
    for (i = 0; i < NET_IPV4_LEN; i += 2) {
        sum += ((uint16_t)src[i] << 8) | (i + 1 < NET_IPV4_LEN ? src[i + 1] : 0);
        sum += ((uint16_t)dst[i] << 8) | (i + 1 < NET_IPV4_LEN ? dst[i + 1] : 0);
    }
    sum += proto;
    sum += len;
    /* 累加 payload */
    const uint8_t* p = (const uint8_t*)payload;
    while (len > 1u) {
        sum += ((uint16_t)p[0] << 8) | p[1];
        p += 2; len -= 2;
    }
    if (len) sum += (uint16_t)p[0] << 8;
    while (sum >> 16) sum = (sum & 0xFFFFu) + (sum >> 16);
    return (uint16_t)~sum;
}

/* ---------- 以太网帧解析 ---------- */

/* 返回帧类型（网络序），0 表示帧太短。 */
uint16_t net_eth_parse(const uint8_t* frame, uint16_t len)
{
    if (len < 14) return 0;
    const net_eth* e = (const net_eth*)frame;
    return e->type;
}

/* ---------- ARP ---------- */

/* 解析 ARP 请求/应答。返回 0 成功并填充 out；负数非法。
 * out_op 可为 NULL。 */
int net_arp_parse(const uint8_t* frame, uint16_t len,
                  uint8_t* out_sha, uint8_t* out_spa,
                  uint8_t* out_tha, uint8_t* out_tpa, uint16_t* out_op)
{
    if (len < 14 + 28) return -1;
    const net_arp* a = (const net_arp*)(frame + 14);
    if (a->htype != htons(NET_ARP_HTYPE_ETH)) return -1;
    if (a->ptype != htons(NET_ETH_TYPE_IPV4)) return -1;
    if (a->hlen != NET_ETH_ADDR_LEN || a->plen != NET_IPV4_LEN) return -1;
    if (out_sha) memcpy(out_sha, a->sha, NET_ETH_ADDR_LEN);
    if (out_spa) memcpy(out_spa, a->spa, NET_IPV4_LEN);
    if (out_tha) memcpy(out_tha, a->tha, NET_ETH_ADDR_LEN);
    if (out_tpa) memcpy(out_tpa, a->tpa, NET_IPV4_LEN);
    if (out_op) *out_op = ntohs(a->op);
    return 0;
}

/* 构造 ARP 应答（op=2），写入 frame 起始处，返回总帧长（含以太网头）。 */
int net_arp_build_reply(uint8_t* frame, uint16_t cap,
                        const uint8_t* my_mac, const uint8_t* my_ip,
                        const uint8_t* req_sha, const uint8_t* req_spa)
{
    if (cap < 14 + 28 + NET_MIN_FRAME - 14 - 28) return -1; /* 含填充 */
    net_eth* e = (net_eth*)frame;
    memcpy(e->dst, req_sha, NET_ETH_ADDR_LEN);
    memcpy(e->src, my_mac, NET_ETH_ADDR_LEN);
    e->type = htons(NET_ETH_TYPE_ARP);

    net_arp* a = (net_arp*)(frame + 14);
    a->htype = htons(NET_ARP_HTYPE_ETH);
    a->ptype = htons(NET_ETH_TYPE_IPV4);
    a->hlen = NET_ETH_ADDR_LEN;
    a->plen = NET_IPV4_LEN;
    a->op = htons(NET_ARP_OP_REPLY);
    memcpy(a->sha, my_mac, NET_ETH_ADDR_LEN);
    memcpy(a->spa, my_ip, NET_IPV4_LEN);
    memcpy(a->tha, req_sha, NET_ETH_ADDR_LEN);
    memcpy(a->tpa, req_spa, NET_IPV4_LEN);

    uint16_t total = 14 + 28;
    if (total < NET_MIN_FRAME) total = NET_MIN_FRAME;
    return (int)total;
}

/* 构造 ARP 请求（op=1），目标 IP 为 tpa。返回总帧长。 */
int net_arp_build_request(uint8_t* frame, uint16_t cap,
                          const uint8_t* my_mac, const uint8_t* my_ip,
                          const uint8_t* target_ip)
{
    if (cap < NET_MIN_FRAME) return -1;
    net_eth* e = (net_eth*)frame;
    memset(e->dst, 0xFF, NET_ETH_ADDR_LEN);       /* 广播 */
    memcpy(e->src, my_mac, NET_ETH_ADDR_LEN);
    e->type = htons(NET_ETH_TYPE_ARP);

    net_arp* a = (net_arp*)(frame + 14);
    a->htype = htons(NET_ARP_HTYPE_ETH);
    a->ptype = htons(NET_ETH_TYPE_IPV4);
    a->hlen = NET_ETH_ADDR_LEN;
    a->plen = NET_IPV4_LEN;
    a->op = htons(NET_ARP_OP_REQ);
    memcpy(a->sha, my_mac, NET_ETH_ADDR_LEN);
    memcpy(a->spa, my_ip, NET_IPV4_LEN);
    memset(a->tha, 0, NET_ETH_ADDR_LEN);
    memcpy(a->tpa, target_ip, NET_IPV4_LEN);

    uint16_t total = 14 + 28;
    if (total < NET_MIN_FRAME) total = NET_MIN_FRAME;
    return (int)total;
}

/* ---------- IPv4 ---------- */

/* 解析 IPv4 头，返回头长度（字节），<0 非法。
 * 规范 7.4：分片包直接丢弃（frag_off 非 0 或 MF 置位）。 */
int net_ipv4_parse(const uint8_t* frame, uint16_t len,
                   uint8_t* out_proto, uint8_t* out_src, uint8_t* out_dst,
                   uint16_t* out_payload_off, uint16_t* out_payload_len)
{
    if (len < 14 + 20) return -1;
    const net_ipv4* ip = (const net_ipv4*)(frame + 14);
    uint8_t ver = ip->ver_ihl >> 4;
    uint8_t ihl = ip->ver_ihl & 0x0F;
    if (ver != 4 || ihl < 5) return -1;
    uint16_t hlen = (uint16_t)ihl * 4u;
    if (len < 14 + hlen) return -1;
    uint16_t total = ntohs(ip->total_len);
    if (total < hlen) return -1;
    if (len < 14 + total) return -1;
    uint16_t frag = ntohs(ip->frag_off);
    if (frag & (NET_IPV4_FRAG_MF | NET_IPV4_FRAG_MASK)) return -2; /* 分片丢弃 */
    uint16_t plen = (uint16_t)(total - hlen);
    /* 校验和 */
    if (net_csum(ip, hlen) != 0) return -3;
    if (out_proto) *out_proto = ip->proto;
    if (out_src) memcpy(out_src, ip->src, NET_IPV4_LEN);
    if (out_dst) memcpy(out_dst, ip->dst, NET_IPV4_LEN);
    if (out_payload_off) *out_payload_off = (uint16_t)(14 + hlen);
    if (out_payload_len) *out_payload_len = plen;
    return (int)hlen;
}

/* 构造 IPv4 头（不含选项），写入 frame 的 14 字节偏移处。 */
void net_ipv4_build(uint8_t* frame, const uint8_t* src, const uint8_t* dst,
                    uint8_t proto, uint16_t payload_len)
{
    net_ipv4* ip = (net_ipv4*)(frame + 14);
    ip->ver_ihl = NET_IPV4_VER | NET_IPV4_IHL_5;
    ip->dscp_ecn = 0;
    ip->total_len = htons((uint16_t)(20 + payload_len));
    ip->id = 0;
    ip->frag_off = 0;
    ip->ttl = 64;
    ip->proto = proto;
    memcpy(ip->src, src, NET_IPV4_LEN);
    memcpy(ip->dst, dst, NET_IPV4_LEN);
    ip->hdr_csum = 0;
    /* net_csum 按网络字节序累加，结果须以网络序写入字段。 */
    ip->hdr_csum = htons(net_csum(ip, 20));
}

/* ---------- ICMP ---------- */

/* 构造 echo 应答（type=0），回显请求的数据原样返回。
 * req_off 是请求 ICMP 头在 frame 中的偏移；req_len 是 ICMP 总长。 */
int net_icmp_build_echo_reply(uint8_t* frame, uint16_t cap,
                              uint16_t req_off, uint16_t req_len)
{
    if (req_off + req_len > cap) return -1;
    if (req_len < 8) return -1;
    /* 原地修改：把 type 从 8 改为 0，重算校验和。 */
    net_icmp* ic = (net_icmp*)(frame + req_off);
    if (ic->type != NET_ICMP_ECHO_REQ) return -1;
    ic->type = NET_ICMP_ECHO_REPLY;
    ic->csum = 0;
    ic->csum = htons(net_csum(frame + req_off, req_len));
    return 0;
}

/* 构造 echo 请求（type=8），id=seq=0，payload 为 pattern。 */
int net_icmp_build_echo_request(uint8_t* frame, uint16_t cap,
                                uint16_t icmp_off, uint16_t payload_len,
                                uint8_t pattern)
{
    if (icmp_off + 8 + payload_len > cap) return -1;
    net_icmp* ic = (net_icmp*)(frame + icmp_off);
    ic->type = NET_ICMP_ECHO_REQ;
    ic->code = 0;
    ic->csum = 0;
    ic->rest = 0;
    memset(frame + icmp_off + 8, pattern, payload_len);
    ic->csum = htons(net_csum(frame + icmp_off, (uint16_t)(8 + payload_len)));
    return 0;
}

/* ---------- UDP ---------- */

/* 构造 UDP 头 + payload，写入 frame 的 14+20 偏移处。 */
void net_udp_build(uint8_t* frame, const uint8_t* src_ip, const uint8_t* dst_ip,
                   uint16_t sport, uint16_t dport,
                   const void* payload, uint16_t payload_len)
{
    uint16_t off = 14 + 20;
    net_udp* u = (net_udp*)(frame + off);
    u->sport = htons(sport);
    u->dport = htons(dport);
    u->len = htons((uint16_t)(8 + payload_len));
    memcpy(frame + off + 8, payload, payload_len);
    u->csum = 0;
    /* UDP 校验和可选，但规范要求校验；此处计算伪头校验和。 */
    uint16_t csum = net_pseudo_csum(src_ip, dst_ip, NET_PROTO_UDP,
                                    (uint16_t)(8 + payload_len), u);
    /* 若结果为 0，规范要求置 0xFFFF；以网络序写入。 */
    u->csum = htons(csum == 0 ? 0xFFFFu : csum);
}

/* 解析 UDP 头，返回 0 成功。 */
int net_udp_parse(const uint8_t* frame, uint16_t payload_off, uint16_t payload_len,
                  uint16_t* out_sport, uint16_t* out_dport,
                  uint16_t* out_data_off, uint16_t* out_data_len)
{
    if (payload_len < 8) return -1;
    const net_udp* u = (const net_udp*)(frame + payload_off);
    uint16_t ulen = ntohs(u->len);
    if (ulen < 8 || ulen > payload_len) return -1;
    if (out_sport) *out_sport = ntohs(u->sport);
    if (out_dport) *out_dport = ntohs(u->dport);
    if (out_data_off) *out_data_off = (uint16_t)(payload_off + 8);
    if (out_data_len) *out_data_len = (uint16_t)(ulen - 8);
    return 0;
}
