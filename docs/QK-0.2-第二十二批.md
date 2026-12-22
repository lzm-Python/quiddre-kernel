# QK 0.2 (Basis) 第二十二批：TCP 与第一个 HTTP 请求

日期：2026-12-22

## 一、这批的判据

不是"编译过了"，是串口里出现这一行：

```
[http] example.com 888 bytes, status: HTTP/1.1 200 OK
[http] body starts: <!doctype html><html lang=en><head><meta charset=utf-8><link
```

张张字节都是 QK 自己发出的 SYN、自己拼的 GET、自己按序收齐的响应。中间没有 Linux，
没有 curl，没有库。

完整链路日志（QEMU pc + e1000 + slirp）：

```
[net] nic 8086:100e at 0:3.0 bar0=febc0000
[net] up: mac 52:54:00:12:34:56 link=1
[net] dhcp ack (server skipped offer) 10.0.2.15
[net] addr 10.0.2.15/255.255.255.0 gw 10.0.2.2 dns 10.0.2.3
[net] ping gw ok
[net] dns example.com = 104.20.23.154
[net] dns www.baidu.com = 182.61.200.108
[tcp] connected 172.66.147.243:80 lport=54037
[http] example.com 888 bytes, status: HTTP/1.1 200 OK
[net] rx=13 tx=14
```

## 二、TCP 写了什么

`kernel/tcp.c`，4 个连接槽，每槽 16 KiB 接收缓冲。

- 主动连接：SYN → SYN/ACK → ACK，ISS 由 tick 混淆，四轮重试各 1 秒。
- 发送：**停等**。一段最多 1460 字节，发出去等 ACK，800 ms 不来就退回同一序号重发，
  最多 5 次。序号回绕用 `(int32_t)(a-b)` 比较，不碰裸 `<`。
- 接收：只接按序段，`seq == rcv_nxt` 才收；重复段与乱序段一律回当前 ACK，让对端补洞。
  这不是最优解，但在无丢包的链路上足够，且实现短到能一眼看完。
- 关闭：FIN/ACK，等对端确认；对端先关时走 LAST_ACK 那一半。
- 校验和：带伪首部（源/目的 IP、协议号 6、TCP 长度），这一项写错就一个包都到不了对端。

明确没写：拥塞控制、窗口缩放、SACK、乱序重组、TIME_WAIT 计时。等真跑在丢包链路上再补。

## 三、踩到的坑：下一跳

第一版 `net_ip_send()` 直接对目的 IP 发 ARP。连 `104.20.23.154` 时永远等不到回应，
SYN 一个都发不出去，日志是 `[tcp] connect timeout`。

原因很基础：目的地址不在本网段时，以太网帧要交给网关，ARP 问的也该是网关。
补了 `next_hop()`：按掩码比对本网段，不在就返回 `gw`，IP 头的目的地址保持远端不变。

## 四、HTTP 自检住在哪

`tcp_selftest()` 由 `net_task` 在 DNS 自检之后调用：解析 example.com → 连 80 →
发 `GET / HTTP/1.0` 带 Host 与 `Connection: close` → 收满 8 KiB 或对端关闭 →
打印状态行与正文开头。

这一层是临时的，只为证明线通。真浏览器不在这里，`qbrowser.qe` 会自己拼请求、自己排版。

## 五、下一步

1. TLS：现在的网站九成是 https，没有 TLS 这套栈只能看纯 http 站点。
   路线是 mbedTLS 或自写 AES/SHA-256/大数 + TLS 1.2 ClientHello。
2. 把网络栈整段下沉到 ring3 的 `netd.qe`，内核只留"给一块 MMIO + DMA 页"。
3. `qbrowser.qe`：HTTP + 纯文本，再看 HTML/CSS 简化排版。

## 六、这批明确没做

- TLS、HTTP/1.1 分块与 keep-alive、重定向、gzip。
- 服务端（listen/accept）——浏览器不需要。
- 中断收包、多连接并发（槽是有的，调度没做）。
