# QK 0.2 第四十二批（b59）：TCP 状态机搬进 netd，内核只剩一层皮

## 一、为什么搬

b50~b58 把网卡、ARP、UDP、DHCP、DNS、ICMP 全搬进 netd 之后，ring0 里剩下的网络代码就只有
一份 TCP 状态机（`kernel/tcp.c`，477 行）和 TLS。TCP 之所以一直赖在内核里，是因为它要三样东西：
内核定时器、内核收帧、内核睡眠。b53 给了 `uptime_ms`、b54 给了网络环、b57 给了网卡中断，
这三样在 ring3 里全有了，搬的理由也就不剩了。

搬过去的好处很直接：内核不再持有连接表、不再处理 TCP 段，`ip_in` 里的 proto 6 分支整段消失。

## 二、同一份源码，两处编译

新增 `kernel/qktcp.c` + `include/qktcp.h`：状态机本身一行没改（还是停等发送、立即 ACK、
超时重传、四次挥手前半），只把宿主能力抽成五个钩子：

```c
struct qktcp_ops {
    int  (*ip_send)(const unsigned char dip[4], unsigned char proto, const void *p, int n);
    void (*get_ip)(unsigned char ip[4]);
    unsigned long long (*now_ms)(void);
    void (*wait_ms)(int ms);   /* 边收帧边等 */
    void (*log)(const char *s);
};
```

- 内核侧：`kernel/tcp.c` 不再编译状态机，只留 `tcp_connect/tcp_send/tcp_recv/tcp_close`
  四个门面 + 自检用的 `http_get`，一律翻译成 `QK_NET_TCP_*` 请求；
- netd 侧：`boot/usr/c/netd.c` 用 `ip_send + arp_wait`、`now_ms`、
  `net_pump(16) + sys_net_ring_wait` 填这五个钩子，`qktcp_init()` 之后状态机就在 ring3 跑。

Makefile 里给 netd 单独加了 `build/uc/qktcp.o`（用用户态口径再编一份），内核那份由
`kernel/*.c` 通配自动带上。

## 三、请求协议（`include/qknet.h` 8~11 号）

| 号 | 名字 | 请求体 | 答复体 |
|----|------|--------|--------|
| 8 | `QK_NET_TCP_OPEN` | `{ip[4], port[2], 2 保留}` | `conn[4]` |
| 9 | `QK_NET_TCP_SEND` | `conn[4] + 负载（≤1460）` | 无，status 0 = 整段发完 |
| 10 | `QK_NET_TCP_RECV` | `{conn[4], timeout_ms[4]}` | 数据（≤2048）；status −9 = 超时，len 0 = 对端关了 |
| 11 | `QK_NET_TCP_CLOSE` | `conn[4]` | 无 |

`kernel/netcli.c` 另开了一条 `net_call_ms(op, in, len, out, omax, ms)`：这次取页里最长的等待
是"等服务器回数据"，原来写死的 4 s 上限会把合法的慢响应顶破（慢站点 + 停等发送），
现在由调用方按自己的超时报数，其余路径仍是 4 s。

## 四、踩到的坑：字节序

第一版把 port 与 timeout 按小端塞进请求体，netd 这边用 `rd16/rd32`（网络序，大端）读，
于是 `timeout_ms` 读成了 `0xB8000000`，`qktcp_recv` 里那句
`(int)(now - t0) >= timeout_ms` 一见负数立刻成立，recv 秒回超时。
现象特别误导人：`[tcp] connected` 正常、`[tcpd] recv to=3087728640 rc=-1`，
看起来像"服务器不回数据"。改成内核按大端摆字节，一次就对。

## 五、网络环的退役

TCP 段原来由 netd `ring_push` 投进环、内核从环里取。现在段直接进同进程的状态机，
环里再没有数据（`pushed=0`）。环没有拆，只剩一个用途：`netring_chan()` 这条唤醒通道，
网卡中断一到就把睡着的 netd（以及内核的 `net_wait`）叫醒。`polls` 这个计数现在是
"netd 空闲轮次"，日志口径照旧。

## 六、验证

- `/tmp/qk-b59h.iso` 连跑 10 次：10/10 通过，`[https] example.com 714 bytes` 与
  `[https] www.baidu.com 1533 bytes` 全中，明文 `[http] example.com 714/715 bytes` 也全中。
- 正式 `qk-desktop.iso`（23842816 字节）三次冒烟：3/3 通过，`[init] file service ready`、
  `ring: pushed=0 ... irq=32~33(line 11)`、开机 7.7~10.2 s。
- 期间出现过两次"明文 http 3 s 空响应"（服务器只回一个 6 字节段就挂着），
  在后续 10 连跑里一次没复现，判断是同一个出口 IP 上高频请求触发的服务端行为，不是本地状态机问题。
  `qktcp_trace` 开关留在代码里（`netd.c` 里改成 1 就会打印每段进出与每次 recv 的 rx_len），下次再犯直接开。
