# QK 0.2 第四十四批（b61）：tlsd 开机自证，把「没人问就不知道通不通」这条路堵上

## 一、为什么

b60 把网卡兜底路径接回了 TCP，但 https 始终没法判：那几条 `[https] … bytes` 其实是
内核 TLS 自检打的，自检在 QK 0.3 第二刀之后已经撤出开机流程，于是 rtl8139 退化机器上
「TLS 到底通不通」成了一个没有判据的问题。服务是被动的，没人来问就永远不发声。

## 二、tlsd 起身先自己取一次页

`boot/usr/c/tlsd.c` 的 `svc_serve()` 在注册完 `tls.req / tls.rep` 之后、进服务循环之前，
自己取一次 `https://example.com/`：

- 成功：`[tlsd] 开机自证：example.com 取回 N 字节，首行「…」`（首行手工截 20 字符，
  kprintf 没有 `%.20s` 这种精度修饰）；
- 失败：`[tlsd] 开机自证失败 rc=N（服务照常开着，等客户端来问）`。

服务本身不受影响，自证只是给这台机器留一条可查的判据。

## 三、自证一跑就炸出来的三个真问题

**1. tlsd 起得太早。** 原来 `tls_service_start()` 挂「链路 up」那一刻，DHCP 还在后头。
tlsd 一睁眼就去查 DNS，`g_ip` 还是 `0.0.0.0`，日志是 `[net] dns: no arp for server` 和
`[tlsd] connect 0.0.0.0:443 失败`。改成 netd/兜底两条路径都不在 up 时拉，
统一挪到 `net_task` 里 DHCP 拿到地址、`[net] addr …` 打完、ping 网关之后才拉。

**2. 74 号只接 TCP，DNS 掉在 default 分支回 -95。** netd 不在的机器上，ring3 的
`net_resolve` 走 74 号，于是 `[tlsd] DNS example.com 失败 (rc -95)`——TLS 连门都进不去。
`tcp_user_bridge` 补了两个 op：`QK_NET_DNS`（体入域名，体出 `ip[4]`，落到 `net_resolve`）、
`QK_NET_PING`（落到 `net_ping`），并把 `timeout_ms` 一路传下去（原来 OPEN 写死 4000）。

**3. 返回值约定搞反了。** `net_resolve` 是「1 成功、0 失败」，我第一版写成 `rok != 0` 就报错，
于是明明查到了 `104.20.23.154`，74 号还是回 -1。这行是最贵的一次：日志里内核侧打印成功、
用户侧打印失败，看着像两个不同的 DNS。

## 四、顺手堵住 DNS 重入

内核 `net_resolve` 的查询 id、`g_dns_done` 都是同一份全局。开机时 `net_task` 的
`tcp_selftest` 和 tlsd 的自证可能同时想查域名，后进来的那个会把前一个的答案吃掉
（现象是 `dns failed`，可 `ping gw ok`）。加一把 `g_dns_busy` 自旋排队，
真正干活的挪进 `net_resolve_locked`。

## 五、ISO 体积那 278 KiB

上一批记的「23846912 → 23568384，原因不明」查清了：不是丢了什么东西，是增量构建没重编
`build/uc` 下的几个 blob（`ktls.o`、`mtest`、`tlsd.qe` 依赖链改过但没触发）。
把 `kernel/*.o` 清掉整编一次，体积回到 23627776——里面还多了 QK 0.3 第三刀的
`kernel/mm.c` 区间表与 `kernel/uva.c` 用户指针校验自检（`[uva] 自检：3/3 个坏指针被挡下`）。
这件事的教训：改过头文件或 Makefile 的依赖关系之后，只信整编出来的数字。

## 六、实测

- QEMU `-device rtl8139`（内核自带驱动 + 74 号本地桥）：开机自证通过，
  `example.com 取回 94 字节`，明文 `[http] example.com 714 bytes`；
- QEMU `-device e1000`（netd 正常路径）：一样通过，`取回 94 字节`；
- `[uva] 自检：3/3 个坏指针被挡下`，`[tlssvc] tlsd.qe 起来了`。

## 七、还没做完

- 自证只取一次、只取一个域名。以后接浏览器时应该改成「取不到就重试一次、再退避」；
- rtl8139 现在有了 https 判据，但退化路径的吞吐没量过（netd 那条路径也没量过）；
- `dma_free` 仍然没有调用方。
