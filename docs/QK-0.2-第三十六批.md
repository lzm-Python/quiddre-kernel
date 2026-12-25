# QK 0.2 (Basis) 第三十六批：进程内定时器（uptime_ms）

日期：2026-12-25

## 一、这批要解决的问题

b51/b52 把驱动与 IP 层搬进 netd 之后，netd 里所有"等多久"都是**按轮次估的**：

- ARP 等 500 轮 `rx_once()` + `sys_sleep(2)`；
- DNS 每轮 500 次、DHCP 每轮 250 次；
- ICMP 1000 轮。

轮次与毫秒并不等价：一轮里有 `rx_once()` 的开销、`sys_sleep` 的实际唤醒误差，
机器快一点慢一点，超时就从 1 秒漂到 3 秒。更要命的是，接下来要把 TCP/TLS 搬过去，
重传计时（RTO）必须踩在真正的时间上，靠数轮次是做不出来的。

所以先给 ring3 一个时钟。

## 二、新增系统调用

| 号码 | 名字 | 返回 |
|---|---|---|
| 63 | `uptime_ms()` | 开机以来的毫秒数（`timer_ticks()` 原样给出） |

`boot/usr/c/libc.c` 里加 `unsigned long sys_uptime(void)`，所有 `.qe` 都能直接用。

内核这边一行：`case 63: r->rax = timer_ticks();`。定时器本来就是毫秒粒度
（`sched_sleep(ms)` 就是 `wake = timer_ticks() + ms`），不需要换算。

## 三、netd 的改动

- `now_ms()` / `ms_left(since, total)` 两个小工具；
- `arp_wait(ip, mac, timeout_ms)`：原来收 `loops`，现在收毫秒，1 秒超时；
- DHCP：总预算 6000 ms，DISCOVER 每秒重发一次，REQUEST 同样；
- DNS：两次尝试，每次 3000 ms；
- ICMP echo：2000 ms；
- 日志带时间：`[netd] 起来了…（开机 16 ms）`、
  `[netd] dhcp ack 0a.00.02.0f (1971 ms)`。

`put_dec()` 顺手补上——之前只有十六进制打印，写毫秒数不方便。

## 四、验证

`/tmp/qk-b53.iso`（23484416 字节）：

```
[netd] 起来了，这次真的接管网卡（开机 16 ms）
[netd] nic up: mac 52:54:00:12:34:56  link up
[netd] dhcp ack 0a.00.02.0f (1971 ms)
[net] dhcp (netd) 10.0.2.15/255.255.255.0 gw 10.0.2.2 dns 10.0.2.3
[net] ping gw ok
[net] dns example.com = 104.20.23.154
[http] example.com 714 bytes, status: HTTP/1.1 200 OK
[tls] chain TRUSTED … handshake done
[net] rx=50 tx=26
```

1971 ms 这个数说明定时器是准的：slirp 不收第一份 DISCOVER，netd 一秒后重发、
第二份拿到 ACK，加起来不到 2 秒。

## 五、下一步

有了毫秒时钟，TCP 的重传/超时才有落脚点。下一批可以把 `tcp.c` 的连接状态机
搬进 netd，内核只留 TLS 与 HTTP 的字节流处理；或者反过来先做"帧推送"——
让 netd 不等内核来问，收到帧就送到内核的共享环里，这样 TCP 的被动收包才不用
每次靠轮询。
