# QK 0.2 (Basis) 第三十四批：网卡真正搬进 netd.qe（内核不再碰寄存器）

日期：2026-12-24

## 一、这批在整体里的位置

第三十三批证明"ring3 进程摸得到网卡"，但那一步只读：复位没做、环没建、RX/TX 没开。
本批把驱动整段搬过去——复位、MAC、MTA、RCTL/TCTL、描述符环、收发全在 `netd.qe` 里，
内核那边只剩"发一帧、取一帧"两个服务调用。

切法沿用第二十一批写下的判断：`kernel/net.c` 里真正跟硬件说话的只有
`net_send_frame` / `net_recv_frame` 那二十几行，ARP/UDP/DHCP/DNS/TCP/TLS 全是协议逻辑。
把这两个原语换成服务调用，上面那一千行一行都不用动——这是"驱动"与"协议"之间最省事的一刀。

## 二、协议与管道

新增 `include/qknet.h`：

| 结构 | 大小 | 内容 |
|---|---|---|
| `qk_netreq` | 8 | `{op, len}`，`QK_NET_SEND=1 / RECV=2 / INFO=3` |
| `qk_netrep` | 8 | `{status, len}` |
| `qk_netinfo` | 8 | `{mac[6], link, pad}` |

三个 `_Static_assert` 卡住布局；帧长上限 `QK_NET_MAX = 1514`。

交付方式照 fsd 的老规矩：内核建两条管道，`kfile_give_pipe_at()` 把 fd 3（读请求）
和 fd 4（写答复）塞给 netd 任务，不走名字服务——内核上下文里没有"连接"这一步，
直接握着 pipe 指针最省事。

## 三、netd.qe 干了什么

`boot/usr/c/netd.c` 重写成接管版（约 380 行）：

1. `pci_nic` 拿条目 → `mmio_map` 映射 BAR0 128 KiB；
2. `CTRL.RST` 复位并等位落，`CTRL.SLU|ASDE` 起链路，关中断、清 ICR、MTA 全零；
3. 读 `RAL0/RAH0` 拼 MAC，全零则认输，否则写回并置 AV；
4. `dma_alloc` 三块：环 2 页（RX 环 0 页、TX 环 1 页）、RX 缓冲 8 页、TX 缓冲 8 页，
   16+16 个 2 KiB 描述符；
5. 配 `RDBAL/RDLEN/RDH/RDT/RCTL`、`TDBAL/TDLEN/TDH/TDT/TCTL/TIPG`；
6. 主循环：fd 3 读 8 字节请求 → 收发或回身份 → fd 4 写答复头（+ 数据）。

## 四、内核那边改了什么

- `kernel/netcli.c`（新）：`net_service_start()` 建管道、`elf_load_blob("netd")`、
  交 fd，`net_service_info/send/recv` 三个原语；等待方式是 `pipe_read` + `sti; hlt` +
  `timer_ticks()` 4000 tick 超时，照 `fsrpc.c` 的 `fs_wait`。
- `kernel/net.c`：`g_nic` 加第三个值 **3 = 网卡在 netd 那边**；`net_init()` 先试服务，
  拿到 INFO 就填 `g_mac/g_link` 直接返回，失败才退回内核自己的 e1000。
  收发两个原语开头加 `g_nic == 3` 分支，并补了 `g_tx_frames/g_rx_frames` 计数
  （否则 `[net] rx=.. tx=0` 看着像没发包）。
- `kernel/main.c`：`net_init()` 从开机早期挪到调度器起来之后，并改成无条件
  `sched_spawn("netd", net_task)`。

## 五、三个真坑

1. **调度器没起来就拉 ring3 进程**。原来 `net_init()` 在 `sched_boot()` 之前跑，
   `elf_load_blob` 把 netd 塞进 task 0，任务永远排不上，第一条日志都发不出来，
   INFO 自然超时（`rc -3`）。挪到调度器之后，netd 落到 task 3，一行行日志就出来了。
2. **报文体读漏了缓冲残留**。`net_wait()` 一次 `pipe_read` 可能把"答复头 + 数据"
   一起吞进 `g_rx`，`rx_take()` 只弹走 8 字节头；取数据那段直接 `pipe_read`，
   没先看 `g_rx` 里剩下的，于是 INFO 永远差 8 字节。补 `rx_pull()` 先把残留吐出来。
3. **总线主控没开**（最费时间的一个）。`pci_nic` 只拷了条目，没写 PCI 命令寄存器；
   卡没有 bus master，DMA 读不到描述符缓冲、也写不回状态位。症状极像"卡不干活"：
   `TDH` 会正常前进（说明它读到了头），但描述符 `status` 永远是 0、抓包里一帧都没有。
   在 61 号调用里补 `cfg[0x04] |= 0x6`（内存空间 + 总线主控）之后，DHCP 一次拿到
   10.0.2.15，全部通。

## 六、验证

同一块 `/tmp/qk-b51.iso`（23472128 字节）连跑三次：

- `[netc] netd.qe running as task 3`
- `[netd] nic up: mac 52:54:00:12:34:56  link up`
- `[net] up (netd): mac 52:54:00:12:34:56 link=1` —— 内核走的是服务分支
- DHCP `10.0.2.15/255.255.255.0 gw 10.0.2.2 dns 10.0.2.3`、`ping gw ok`
- DNS `example.com`、`www.baidu.com` 两个域名解析成功
- `[http] example.com 714 bytes, status: HTTP/1.1 200 OK`（gzip 体解开后 714 字节）
- `[tls] serverhello ok, suite 1301`、证书链 2 张、CertificateVerify ok、
  `chain TRUSTED`（云主机出口的 ALB 中间人证书，属测试环境正确行为）
- `[net] rx=70 tx=36`，无 `netd timeout`、无 PAGE FAULT
- 挂 QFS 盘跑同样通过，历史/书签落盘不受影响

说明 TCP/TLS 那一整条链路现在骑在 netd 的"发一帧、取一帧"上，浏览器取页路径未变。

## 七、留下的账

- `dma_alloc` 没有 `dma_free`，netd 只在启动时调一次，够用但会漏。
- 内核 `net.c` 里 e1000 那段（约 200 行复位/建环/收发）留着当 fallback，
  netd 起不来就用它——是否删掉等下一批决定。
- 下一步该搬的是 ARP/UDP/DHCP/DNS；TCP/TLS 依赖内核定时与重传，要等"进程内定时器"
  才谈得上搬。
