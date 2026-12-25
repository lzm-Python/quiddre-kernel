# QK 0.2 (Basis) 第三十五批：ARP/UDP/DHCP/DNS 一起搬进 netd.qe

日期：2026-12-25

## 一、这批在整体里的位置

第三十四批把"发一帧、取一帧"换成了服务调用，网卡归 netd，但协议层还全在内核。
本批把 ARP、UDP、DHCP 客户端、DNS 解析、ICMP ping 一并搬过去——从此 IP 地址、
ARP 表、DHCP 事务号、DNS 事务号这些"网络状态"只存在 netd 进程里，内核不再持有。

TCP/TLS 仍留在内核：它们依赖内核定时器做重传与超时，netd 里没有时钟，
要搬得先有"进程内定时器"。那是一条单独的活。

## 二、协议扩展（include/qknet.h）

| 操作 | 体入 | 体出 |
|---|---|---|
| `QK_NET_ARP=4` | `ip[4]` | `mac[6]`，status 0 解析到 / -1 没应答 |
| `QK_NET_DHCP=5` | 无 | `struct qk_netipinfo`（ip/mask/gw/dns，16 字节） |
| `QK_NET_DNS=6` | 域名串（≤127） | `ip[4]` |
| `QK_NET_PING=7` | `{ip[4], seq16}` | 无，status 0 = 有回包 |

`qk_netipinfo` 加 `_Static_assert(sizeof == 16)`。

## 三、netd 里新长出来的那一层

全部从 `kernel/net.c` 原样搬，只把"等包"从 `net_pump()` 换成自己的 `rx_once()`
（它本来就握着网卡，不需要再问谁要帧），把 `sched_sleep` 换成 `sys_sleep`：

- ARP 表 8 项、`arp_send/arp_learn/arp_lookup/arp_in`，代答自己地址的请求；
- `ip_send()` 自己拼 IPv4 头（DF、id 递增、校验和）；
- `udp_send()`、DHCP 客户端（DISCOVER 重发→OFFER/直接 ACK→REQUEST→ACK，
  掩码/网关/DNS 缺失时按 24 位掩码与"网关=IP 末位改 1"补默认）、
  DNS（A 记录、支持指针压缩）、ICMP echo；
- 收包分发 `frame_in → arp_in / ip_in → icmp_in`、`udp_in → dhcp_in / dns_in`；
- 所有"等一下"的循环都用 `rx_once()` + `sys_sleep(2..4)`，超时按轮次折。

## 四、内核这边剩下什么

- `net_service_arp/dhcp/dns/ping` 四个原语（`kernel/netcli.c`），都是
  "写 8 字节头 + 可选的体，读 8 字节头 + 可选的体"。
- `net_dhcp()`：`g_nic == 3` 时只问 netd 要四元组，抄进 `g_ip/g_mask/g_gw/g_dns`，
  打一行 `[net] dhcp (netd) …`。
- `net_resolve()`、`net_ping()`：直接转发给服务。
- `net_ip_send()`：仍由内核拼 IP 头（TCP 的重传/窗口/定时都在内核，包头没必要过管道），
  但下一跳 MAC 问 netd 的 ARP 服务要。
- 内核自己那份 ARP 表、DHCP 客户端、DNS 解析器原样留着当 fallback（`g_nic != 3`）。

## 五、一个坑

`QK_NET_DHCP` 的答复忘了填 `rep.len`。netd 侧日志明明打了 `dhcp ack 0a.00.02.0f`，
内核却报 `dhcp (netd) failed`——因为答复头里长度是 0，客户端按"零字节体"收了，
校验 `sizeof(qk_netipinfo)` 自然不过。补上 `rep.len = sizeof(info)` 即通。
（后面 ping 探针反而是通的，正好证明 ARP/PING 两条服务没毛病，只有 DHCP 那条的
长度字段漏了。）

## 六、验证

`/tmp/qk-b52.iso`（23484416 字节），带 QFS 盘连跑三次：

- `[net] up (netd): mac 52:54:00:12:34:56 link=1`
- `[netd] dhcp ack 0a.00.02.0f` → `[net] dhcp (netd) 10.0.2.15/255.255.255.0 gw 10.0.2.2 dns 10.0.2.3`
- `[net] ping gw ok`（走服务，netd 里 ARP+ICMP）
- `[net] dns example.com = 104.20.23.154`、`www.baidu.com = 182.61.200.110`（走服务）
- `[http] example.com 714 bytes, status: HTTP/1.1 200 OK`（TCP 在内核、ARP 在 netd）
- `[tls] serverhello suite 1301 … chain TRUSTED … handshake done`
- `[net] rx=48 tx=25`，无 `no arp`、无超时、无 PAGE FAULT
- 挂盘跑历史/书签照旧，浏览器取页路径未变

## 七、一次没能复现的 double fault

正式 ISO 第一次冷启动时，在 `[elf] netd: 3 segs, 10 pages` 之后、
`task … queued` 之前打过一次 `EXCEPTION 8: double fault`（rip 在
`0xffffffff8002a407`、`cr2 = -8`、`rsp = 0`）。此后同一块 ISO 连跑五次全部正常，
`/tmp/qk-b52.iso` 也连跑三次正常。目前记为"冷启动一次性异常"，不作结论；
下次若再撞上，从 `sched_spawn_user` 里 `task_prime()` 那段与 `g_stacks[i]` 查起。

## 八、留下的账

- TCP/TLS 还在内核，`ip_send` 也在内核——等"进程内定时器"才有下文。
- 内核那份 ARP/DHCP/DNS 死代码（fallback）与本批新代码有重复，下批决定去留。
- 内核 `net_pump()` 在 `g_nic == 3` 时收到的原始帧里若混进 ARP，
  内核那份 `arp_in` 会用自己的 `g_ip` 回应一次；目前无害，但两处都答 ARP 属重复。
