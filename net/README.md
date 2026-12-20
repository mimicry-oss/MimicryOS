# MimicryOS 网络协议栈 — M0 主机侧核心

本目录是按《MimicryOS 网络设计与实现规范 v0.1》附录 A 的 **M0 里程碑**实现的协议栈核心。
全部代码在主机上编译测试，**不依赖内核、网卡、QEMU 或 libc 之外的东西**。

## 范围（对应规范 5.1）

| 模块 | 文件 | 规范依据 | 主机测试 |
|---|---|---|---|
| 帧通道分片/重组 | `frame.c/.h` | 4.2 / 10 节 | `test_frame.c` |
| 以太网/ARP/IPv4/ICMP/UDP | `eth.c/.h` | 5.1 / 10 节 | `test_eth.c` |
| TCP 客户端 | `tcp.c/.h` | 5.1 / 6 / 10 节 | `test_tcp.c` |
| DNS A 记录 | `dns.c/.h` | 5.1 / 10 节 | `test_dns.c` |

**明确不做**（规范 v1 非目标）：IPv6、TLS、DHCP、TCP 监听、原始套接字、多网卡/路由、
分片重组（收到分片直接丢弃）、内核级 socket。

## 构建与测试

```sh
sh net/build.sh          # 或 cd net && CC=gcc sh build.sh
```

GitHub Actions 的 `net-host-tests` job 每次 push/PR 自动跑这套测试，
并作为 `preview-release` 的前置依赖。

## 关键设计约定

1. **字节序**：所有多字节字段以网络序存储。校验和 `net_csum` 按 big-endian 累加，
   **写回校验和字段前必须 `htons()`**（曾因漏掉这一点产生错误，测试已覆盖）。
2. **无隐式 libc 依赖**：`htons/ntohs/htonl/ntohl` 在 `eth.h` 内自持，
   运行时检测字节序，主机侧和 Ring3 侧都能用。
3. **安全红线**（规范 7 节）：
   - 所有长度/偏移/数量先校验后使用；畸形、截断、校验和错误一律丢弃不回复。
   - IPv4 分片包（`MF` 置位或偏移非 0）直接丢弃。
   - 帧通道队列满时通过 `net_yield_fn` 让出 CPU 重试，并有 `yield_limit` 上限，
     杜绝无调度死循环。
   - DNS 域名压缩指针跟随深度限制为 8，防循环。
4. **TCP 重传**：`net_tcp_send()` 后平台须调用 `net_tcp_arm_retrans(pcb, now)`，
   之后由 `net_tcp_tick(pcb, now)` 以 PIT tick 驱动；超时 5 次转 `TCP_ERROR`。
   起始 RTO 1 秒（100 tick），每次翻倍。

## 统一协议栈（`stack.c/.h`，规范第 8 节）

`net_stack` 把上述模块收口成一个服务核心，对外只依赖四个平台函数：
`recv_frame` / `send_frame` / `now` / `rand`（`net_platform`）。

- 已测试：`net_stack_init`、`net_stack_poll`（ARP 请求/应答、ARP 缓存学习）、
  `net_stack_ping`（ARP + ICMP echo）、`net_stack_resolve`（UDP/DNS 查询与应答解析）。
- `net_stack_http_get` 已做端到端主机测试（`test_http.c`，脚本化对端注入
  SYN+ACK→HTTP 响应→FIN），覆盖规范第 10 节 HTTP 条目。
- 注意：端到端测试用脚本化对端，验证的是协议栈**逻辑正确性**，不是真实网络连通性；
  真实网卡要等 M1。

## 平台抽象（进入 M1 时要接的四个函数）

规范要求协议栈核心只依赖「收帧、发帧、取时间、取随机数」四个函数：

- **收帧**：驱动服务经帧通道送来完整以太网帧 → 调用 `net_ipv4_parse` / `net_arp_parse`
  / `net_tcp_parse`。
- **发帧**：`net_tcp_pcb.send_fn(ctx, frame, len)` 回调 —— 目前由主机测试用
  `cap_send` 捕获；M1 时改为经 IPC 帧通道发给驱动服务。
- **取时间**：`net_tcp_tick(pcb, now)` 的 `now`，M1 时接 PIT tick。
- **取随机数**：`net_tcp_init` 的 `iss` 与 `net_dns_init` 的 `txid` 由平台提供，
  M1 时按规范 8 节用 RDTSC + 计数器混合（当前主机测试用固定值）。

## 接手提示

- 当前是**纯逻辑核心**，没有任何真实网卡 I/O；`feed()` 之类的模拟函数只在测试里。
- 下一步 M1 需要内核能力 N2/N3/N5/N6/N7/N10（见规范附录 A），要改内核；
  改前先跑 `tools/ci.sh` 确认基线，改后再跑一次确认不破坏现有功能。
- 字节序相关改动务必跑全 `net/build.sh`，`test_eth` 覆盖了构造→解析的往返校验。
