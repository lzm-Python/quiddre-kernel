# QK 0.2 (Basis) 第三十八批：内核真正睡在帧上

日期：2026-12-25

## 一、b54 留下的问题

b54 的环解决了"每帧一问一答"，但内核收帧还是**定时轮询**：TCP 的每个等待循环都是

```
net_pump();   /* 抽干环 */
sched_sleep(2);
```

也就是每 2 毫秒醒来去环里看一眼。一次取页要睡 800 多次（实测 `slept=836`），
即使没帧也照样被定时器叫醒，白白上下 800 次上下文。

## 二、做法：让 netd 叫门

加一个内核等待通道（`sched_wake` 那套现成的）：

- `kernel/sched.c` 新增 `sched_block_timed(chan, ms)`——内核上下文里带超时地阻塞，
  和 `sched_sleep` 同一条路（`sched_yield`），区别是带通道、可被 `sched_wake` 提前叫醒；
- `kernel/netring.c` 新增 `netring_have()`（环里还有没有帧）和 `netring_chan()`
  （等待通道地址，借用内核里那块 `g_ready` 的地址当唯一 key）；
- 65 号系统调用 `net_wake()`：netd 每投一帧就调一次，
  内部 `sched_wake(netring_chan())`，返回叫醒几个任务；
- `kernel/net.c` 新增 `net_wait(ms)`：

```
net_pump();                                    /* 先抽干 */
if (环空) sched_block_timed(通道, ms);          /* 睡，等 netd 叫 */
net_pump();                                    /* 醒来再抽一遍 */
```

- 所有等待点换成 `net_wait`：`net.c` 的 ARP/ping/DNS/DHCP 循环、`tcp.c` 四处、
  `tls.c` 一处；超时从 2~5 ms 放宽到 20 ms（DHCP 的 250×4ms 改成 100×10ms，仍约 1 秒一轮）。

道理很简单：**有帧就立刻醒（延迟不增加），没帧就放心睡**，超时只当保险丝。

## 三、效果

同一台 QEMU、同一个 example.com：

| | b54（2ms 轮询） | b55（睡在通道上，20ms 保险丝） |
|---|---|---|
| example.com 取页 | 714 字节 OK | 714 字节 OK，TLS 通过 |
| 睡了几次 | 836 | 107 / 170 / 201 / 241 |
| 被 netd 叫醒 | — | 8 / 9 |

`slept` 降了 4~8 倍，`woken` 证明"睡着时被帧叫醒"这条路径真的走到了，
不是靠超时放出来。日志里加了一行 `[net] ring: pushed=… dropped=… slept=… woken=… at … ms`。

## 四、一个要记下来的坑（不是这批引入的）

为了确认放宽超时有没有副作用，两版各跑六次：

```
/tmp/qk-b54.iso ok=5 bad=1
/tmp/qk-b55.iso ok=5 bad=1
```

**b54 本身就有约六分之一的偶发失败**，b55 没有让它变差。失败现场的特征完全一致：
netd 只推出 2 帧（SYN-ACK 各一次）、内核 `rx=2`，之后 SYN 重发四轮都收不到任何回包，
日志是 `[tcp] connect timeout`。抓包留了 `/tmp/n54.pcap` 的旧证据：
SYN-ACK 到过网卡，但内核当时没收。

结论：这是测试环境（slirp）与内核 TCP 之间的旧账，跟唤醒通道无关，
下一批打算专门查"为什么 SYN-ACK 全丢"——如果 slirp 只是偶发不回，那就靠重试兜住；
如果是内核把 SYN-ACK 吞了（比如半开连接残留），要在 `tcp_in` 里补日志定位。

## 五、下一步

- 查上面这个偶发失败（优先级最高，先把可靠性做上去）；
- `netd.wake` 只叫醒一个消费者，将来若多任务同时等帧，要改成"叫醒全部"或分发；
- 环空即睡已经做到，接下来可以让 netd 在没请求时也睡在网卡中断上（现在还是 1ms 轮询网卡环）。
