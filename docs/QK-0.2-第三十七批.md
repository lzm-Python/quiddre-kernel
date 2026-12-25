# QK 0.2 (Basis) 第三十七批：网络环——netd 主动把帧投给内核

日期：2026-12-25

## 一、这批要解决的问题

b52 之后内核收帧还是"一问一答"：TCP 每次要包，就得发一条 `QK_NET_RECV` 请求，
netd 收到请求才去读一次网卡环。问题有三个：

1. 每帧两次上下文切换（内核→netd→内核），TCP 一个握手来回就是十几帧；
2. netd 只在被问的时候读环，两次请求之间的帧就压在网卡环里，
   环一满（16 个描述符）就丢——TLS 那种连发数据最容易踩；
3. 内核没法"等"帧，只能轮询，空转时白烧 CPU。

## 二、做法：一块共享内存当环形队列

新增 `include/qknetring.h`：

```
第 0 页   struct qk_ring_hdr { head, tail, cap, dropped, to_kernel, from_service }
第 1 页起 32 个槽，每个 2052 字节 = 4 字节长度 + 2048 字节帧
整块 18 页（72 KiB），pmm_alloc_contig 一次拿连续物理页
```

单生产者（netd）/ 单消费者（内核），不加锁：

- netd 写槽 → `__asm__ volatile("" ::: "memory")` → `tail++`；
- 内核读 `head`，取槽，再 `head++`；
- 满了一律丢新帧并 `dropped++`（宁可丢，不可阻塞网卡）。

映射：内核建环后，64 号系统调用 `net_ring()` 把整块映射进调用者
（固定 `0x26000000`），netd 启动时挂一次。

## 三、谁推、谁收

netd 的 `frame_in()` 里分流：

- `0x0806` ARP → 自己处理（代答/记表）；
- `0x0800` 且 proto=6（TCP）→ **推进环**，TCP 状态机在内核，netd 不碰；
- 其余（ICMP/UDP：DHCP、DNS）→ 自己处理。

内核 `net_service_recv()` 先 `netring_pop()`，环空才退回老的 `QK_NET_RECV`。

## 四、两个坑

1. **netd 空闲时其实在睡**。第一版把"空闲轮询"写在 `sys_read(3)` 返回 0 之后，
   跑起来只推出 2 帧、TCP 握手全超时。原因在 `kernel/proc.c` 的 read 分支：
   管道读**空**时会 `block_retry()` 把任务挂到管道等待队列上——不是返回 0。
   netd 一直睡在管道上，网卡环没人读。补 `sys_set_nonblock(3, 1)` 之后，
   空闲路径才真的在跑：23 帧全部推出去，`dropped=0`。
2. **收帧计数记了两遍**。`net_pump()` 里原本有 `g_rx_frames++`，
   b51 又在 `net_recv_frame()` 里加了一次，于是 `rx=46 / pushed=23` 对不上。
   去掉 `net_pump()` 那一处，现在 `rx == pushed`。

## 五、验证

`/tmp/qk-b54.iso`（23488512 字节），带 QFS 盘连跑两次，结果完全一致：

```
[ring] 32 slots, 72 KiB at phys 0x000000000010e000
[netd] 网络环挂上了：32 个槽，收到 TCP 帧直接投给内核
[net] up (netd): mac 52:54:00:12:34:56 link=1
[netd] dhcp ack 0a.00.02.0f (1978 ms)
[net] dhcp (netd) 10.0.2.15/255.255.255.0 gw 10.0.2.2 dns 10.0.2.3
[net] ping gw ok
[net] dns example.com = 104.20.23.154
[http] example.com 714 bytes, status: HTTP/1.1 200 OK
[tls] handshake done, server authentication ok
[net] rx=23 tx=22   [net] ring: pushed=23 dropped=0
```

`rx == pushed` 说明每帧都从 netd 主动送到了内核，没有一帧靠"问"拿。
抓包对照：SYN-ACK 一进来就被推进环，内核下一个 `net_pump()` 就吃到，
不再有"三次 SYN 重发"那种超时重试。

## 六、下一步

环有了，下一步可以把"内核等帧"做成真正的睡眠：netd 推帧时顺手往一条
`netd.wake` 管道写一个字节，内核 `net_pump()` 改为"环空就睡在管道上"，
TCP 的等待循环就不用每 2 ms 醒一次。
