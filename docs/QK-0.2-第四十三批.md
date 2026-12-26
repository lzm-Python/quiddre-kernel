# QK 0.2 第四十三批（b60）：DMA 能还了，网卡交回去也不用白等

## 一、背景

b59 之后 ring0 里已经没有 TCP 状态机，所有连接都在 netd 里跑。随之冒出来三个硬问题：

1. `dma_alloc`（62 号）的 32 个槽位是硬轮转，用满一圈就覆盖还活着的映射，而且分配出去的
   连续物理页永远还不回来——每换一次网卡就漏掉 2 MiB；
2. netd 起来发现自己驱动不了网卡时，旧行为是打印一行「初始化失败，停机」直接 `return 1`；
   内核那边还按 b58 的设计 3 轮 × 12 s 等它，于是开机白等 36 秒才退回自带驱动；
3. 更严重的是 b59 把 TCP 搬走之后，`g_nic=1/2` 的兜底路径（网卡在 kernel 自带驱动那边）
   只剩 ARP/DHCP/DNS/ICMP，取页全哑——一条 TCP 都发不出去。

## 二、DMA 记成账

`kernel/pmm.c` 加了 `pmm_free_contig(phys, n)`：按页号清位、`g_pages_used -= n`。

`kernel/proc.c` 把原来的 `static int dslot; dslot = (dslot+1)%32` 换成一张账：

```c
struct dma_slot { int used; int pages; uint64_t phys; uint64_t va; };
static struct dma_slot g_dma[32];
```

- 62 号 `dma_alloc` 改成找第一个 `!used` 的槽；一个空槽都没有时，`pmm_free_contig`
  把刚拿到的页还回去，并打印 `[dma] 32 个槽位全占着了，先 dma_free`；
- 新增 77 号 `dma_free(va, pages)`：由 `va` 反算槽位，核对 `g_dma[slot].va == va`，
  逐页 `vmm_unmap_in(pml4, ...)`，再 `pmm_free_contig`，最后清 `used`。
  `kernel/sysabi.c` 名字表追加 `/* 77 */ "dma_free"`。

这一批只把「还」这条路铺通，还没有调用方——netd 现在一个网卡用到关机，没有换卡的动作。
真正的用处是后面做网卡热切换、以及 netd 重载时不再漏页。

## 三、netd 起不来就立刻回话

`boot/usr/c/netd.c` 的 `main()`：`nic_up()` 失败不再 `return 1`，改成

- 打印 `[netd] 没有我能驱动的网卡，回话给内核让它自己上`；
- `sys_set_nonblock(3, 1)` 之后死循环：读到 8 字节 `qk_netreq` 就回
  `qk_netrep{status = -3, len = 0}`，读不到就 `sys_net_ring_wait(8)`。

内核 `net_init()` 拿到的第一个答复就是 `-3`，立刻走兜底，不再 3 轮 × 12 s 地等。

## 四、兜底路径把 TCP 接回来

网卡交回内核自带驱动（e1000 直连或 rtl8139）时，netd 已经不在了，但 ring3 的 `tlsd`
还指着这条路取页。所以：

- `kernel/net.c`：`ip_in` 里 `proto == 6 && net_local_nic()` 时把段交给 `qktcp_input`；
  新增 `int net_local_nic(void) { return g_nic == 1 || g_nic == 2; }`；
- `kernel/tcp.c`：新增 `g_tcp_local` 与 `tcp_local_init()`，把 `k_ip_send = net_ip_send`、
  `k_get_ip = net_get_ip`、`k_now_ms = timer_ticks`、`k_wait_ms = net_wait`、`k_log = kprintf`
  填进 `struct qktcp_ops` 后 `qktcp_init()`。`tcp_connect/send/recv/close/state` 全部按
  `g_tcp_local` 二选一——本地 `qktcp_*`，或者 `QK_NET_TCP_*` 请求；
- 74 号 `net_call` 改成 `net_local_nic() ? tcp_user_bridge(...) : net_call_ms(...)`。
  `tcp_user_bridge(op, in, len, out, omax)` 把 8~11 号请求体原样翻成本地 `qktcp_*`，
  OPEN 回 4 字节 conn、RECV 回数据或 `-9`（超时）。
- 两条兜底成功点各补一次 `tls_service_start()`——b59 之后它只挂在 netd 分支上，
  于是网卡一回退，tlsd 就再也起不来，https 全是空的。

## 五、实测

QEMU + `-device rtl8139`（内核自带驱动这条退化路径）：

- 开机不再白等：`[netd] 没有我能驱动的网卡…` → 立刻 `[net] up (rtl8139)`；
- DHCP 正常：`[net] dhcp ack (server skipped offer) 10.0.2.15`；
- 明文取页稳定：`[http] example.com 714 bytes, status: HTTP/1.1 200 OK`，连跑 3/3；
- tlsd 在退化路径上起得来：`[tlssvc] tlsd.qe 起来了，任务 4`、`[tlsd] 服务态就绪：tls.req / tls.rep`。

QEMU + `-device e1000`（netd 正常路径）回归 3/3：`[net] up (netd)`、
`[http] example.com 714 bytes`、ring 统计行正常，开机 8 秒级。

## 六、还没做完的

- `dma_free` 只有 API，没有调用方，下一批接网卡热切换或 netd 重载时才会真用上；
- rtl8139 退化路径只验到明文 http。https 这一批之前是靠内核那份 TLS 自检打的，
  现在自检已经不在开机流程里，所以「rtl8139 上跑 https」要等下一批给 tlsd 加一次
  开机自证（`tlsd` 服务态起来后主动取一次页），才谈得上判据；
- b60 一路 ISO 体积从 23846912 掉到 23568384（约 278 KiB），原因仍未查明。
