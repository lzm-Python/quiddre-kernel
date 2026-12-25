# QK 0.2 第四十批（b57）：网卡中断到手，netd 不再空转

日期：2026-12-25

## 一、这批要解决什么

b56 修掉了偶发 `connect timeout`，代价是 netd.qe 空闲时"先连转 64 轮再 `sys_sleep(1)`"。
一次取页三次请求下来，空转计数 3.4 万到 24 万（`poll` 行里的 `polls=`），
CPU 白白烧在扫描述符上。真正的解法只有一个：**网卡真的会敲门**。

这批把 e1000 中断接进来，让 netd 空下来就睡，中断到了内核把它拍醒。

## 二、机制

1. **内核挂钩子**：`kernel/netirq.c`。netd 起来了之后，内核自己扫一遍 PCI 找到网卡，
   把 bar0 用 `vmm_map_mmio` 映射 64 KiB，读 PCI 配置 0x3C 拿中断线（QEMU 给 11），
   然后 `irq_register(line, nic_irq)`。IDT/PIC 那套是现成的，钩子一挂就通。
2. **中断里做什么**：读一次 ICR（0x00C0，读清），把所有挂起的位摘掉再 EOI（EOI 由
   分发器在钩子之前做）；然后 `sched_wake(netring_chan())` —— 把睡在环通道上的任务叫醒。
   不读 ICR 的话中断线一直拉着，机器会卡在中断里。
3. **netd 侧开中断**：`nic_up()` 收完描述符、开好 RCTL 之后再写
   `IMS = RXT0|RXO|RXDMT0 (0x80|0x40|0x10)`。开早了描述符还没挂，会白收一堆溢出中断。
4. **新增 66 号系统调用 `net_ring_wait(ms)`**：`sched_block_timed_from(r, netring_chan(), ms)`，
   睡在环通道上带超时。netd 空闲时调它，8 ms 只是保险丝；正常路径靠中断/请求叫醒。
5. **请求也叫**：`netcli` 把请求整份写进管道之后补一句 `sched_wake(netring_chan())`，
   否则 netd 要等保险丝到点才看见请求，一次取页白搭几十毫秒。

效果：`polls` 从 b56 的 3.4 万~24 万降到 **497~1347**（约 −99%），
取页耗时 7.2~13.5 s，和 b56 的 7~11 s 同一档。

## 三、这批踩出来的三个真 bug

### 1. 用户任务带着 cr3=0 被调度（0x1000000 取指缺页）

现场：`[user] PAGE FAULT at 0x0000000001000000 err=0x0000000000000014 rip=0x0000000001000000`，
正好是某个 `.qe` 的入口地址，err 的 bit2/bit4 说明是"用户态取指、页不存在"，
也就是拿着**内核页表**去跑用户入口。

根因：`sched_spawn_user()` 一上来就把 `state = T_RUNNABLE`，而 `cr3` 是 spawn 返回之后
才由 `sched_set_cr3()` 补上的。中间只要被计时器抢走一次，调度器就跳进一个 cr3=0 的半成品任务。

修法：`sched_spawn_user(name, entry, stack, cr3)` 直接收 cr3，**所有字段填完、栈帧伪造完，
最后一行才把 state 置 RUNNABLE**；`sched_spawn()`（内核线程）同样改顺序。
b52 那次"冷启动 double fault 未复现"的近邻，大概也是这一族。

### 2. netd 的 `set_nonblock(3,1)` 被管道交接抹掉

现场：取页全失败，`pushed=2 polls=1`，netd 逐条答完 SEND（`tx=12`，全是 SYN 重传），
但就是再也不回到空闲分支去收帧 —— 因为 `sys_read(3)` 睡死了。

根因：`net_service_start()` spawn 完 netd 才 `kfile_give_pipe_at(t, 3)`，
而 b57 改过 spawn 顺序后 netd 可能抢在前面执行 `sys_set_nonblock(3,1)`；
管道交接时新建的 fd 条目 `nonblock = 0`，那次设置就白设了。

修法：交接完立刻由内核代设 —— 新增 `kfile_set_nonblock_task(tid, fd, on)`，
`net_service_start()` 在 `kfile_give_pipe_at(g_req, 0, t, 3)` 后面紧跟一句，
把仲裁权收归内核，不跟 netd 的启动时序赌。

### 3. 只在"空闲分支"收帧会饿死

第一版把 `net_pump(16)` 放在空闲分支（b54/b56 就是那样），只把轮转换成"轮首先收帧"，
结果三页全失败、`pushed` 少 3 帧。结论写在这：**收帧必须在每一轮的最前面做，
不能挂在"没有请求"这个条件上** —— 内核连着来请求时，这一轮永远走不到空闲，
网卡里的响应帧就跟着压死。最终版本仍保留了 idle 前的 `net_pump(16)`，
但主循环结构保证请求处理完立刻回到轮首。

### 4. 两个 spawn 挤在同一个任务槽上（fsd 和 netd 撞车）

现场：`[elf] task 3 queued for fsd` 和 `[elf] task 3 queued for netd` 前后脚出现，
netd 一句都没打印、`INFO` 4 s 超时，内核退回自己的驱动；随后 `[fs] fsd did not answer`。

根因：`sched_spawn_user()` 选槽时扫的是 `T_FREE`（其次 `T_DEAD`），
但"选中"和"挂牌"之间不是原子的。b57 把 `state = T_RUNNABLE` 挪到最后之后，
两个 spawn 交错时后来那个仍然看见同一个空槽，两个任务写进同一份 `struct task`。

修法：一进函数就用 `T_BLOCKED`（`chan = 0`、`timed = 0`）把槽位占死 ——
调度器只跑 `T_RUNNABLE`，占住的槽谁也调度不到；字段填完、栈帧伪造完，最后一行才放 `T_RUNNABLE`。
现在 `task 3 = netd / task 4 = fsd`（或反过来）固定不撞。

## 四、验证

QEMU（`-M pc -m 256M`、user netdev + e1000、`-display none`），同一 ISO 连跑 12 次：

- 先跑 12 次、再跑 8 次，**20/20 三次取页全过**（http example.com 714~715 / https example.com 714~715 / https www.baidu.com 1532~1533）
- `irq=31~34`，`dropped=0`，`polls=497~1347`，`pushed=23~25`
- 带 QFS 盘（`-drive file=/tmp/qfs57.img,if=ide,format=raw`）两次，同样全过
- 正式 `qk-desktop.iso`（23529472 字节）三次冒烟全过（9.6~9.7 s）
- `[fs] fsd did not answer (rc -4)` 偶发（约 1/4，且只出现在 fsd 抢先拿到 task 3 的那几次），
  是 fs 服务注册与内核探测的时序旧账，取页不受影响；这批没动它。

## 五、还没做的

- `dma_alloc` 依然没有 `dma_free`
- 内核 `net.c` 里 e1000 + ARP/DHCP/DNS 的老 fallback 还在（netd 起不来时兜底用，这次也真兜住过一次）
- 证书有效期检查未接 `kernel/rtc.c`
- `netd` 的 `read_body()` / `arp_wait()` 里还有 `sys_sleep(1)` 死等，缺期限
