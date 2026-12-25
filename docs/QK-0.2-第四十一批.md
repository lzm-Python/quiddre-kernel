# QK 0.2 第四十一批（b58）：netd 死等加期限 + 证书有效期接 RTC + 服务启动竞态根治

## 一、netd 不再无限期死等

`boot/usr/c/netd.c` 新增 `read_body_t(dst, n, timeout_ms)`：报文体没在 500 ms 内到齐就返回负数，`read_body()` 变成它的薄包装（不带期限）。

- SEND 分支改成"体没跟上就回 `rep.status = -2`"，不再硬发半截帧（半截帧会让对端收一个残缺的 TCP 段，属于更难查的故障）。
- `arp_wait` / `icmp_ping` / DHCP / DNS 里所有的 `sys_sleep(2)` 全部换成 `sys_net_ring_wait(2)`，netd 内部已经一个 `sys_sleep` 都不剩：等待一律挂在网络环的唤醒通道上，来帧立刻醒。

## 二、证书有效期接真实时钟

之前 `x509_verify()` 只查签名链和主机名，证书过期了也照样放行。本批补上：

- `time_key()` 解析两种 DER 时间：UTCTime（tag 0x17，`YYMMDDHHMMSSZ`，50~99 归 19xx、其余 20xx）与 GeneralizedTime（tag 0x18，`YYYYMMDDHHMMSSZ`）。
- `now_key()` 从 `rtc_read` 取年月日时分秒换算成同一个数值键；年份 < 2020 或 > 2100 视为 RTC 不可信，返回 0 直接放行（宁可放过也不要把一台没电池的机器彻底锁死在网上）。
- `struct cert` 加 `nb_key / na_key`，`cert_parse` 解析 validity 段；`x509_verify` 在主机名检查之后校验叶证书与链上中间证书的有效期，打印一行 `[x509] validity: today ..., cert ... .. ...`。
- 新增开机自检 `x509_time_selftest()`，在 `sched_boot()` 之前跑，日志 `[x509] time parse selftest: utc=20260101 gen=19990101 ok`。

## 三、文件服务启动失败的真凶：fd 3/4 被抢

症状：`[fs] fsd did not answer (rc -4)` → `[init] file service failed to start`，概率随主机负载上升，b57 的官方 ISO 上交替复测也 3/3 复现，说明不是 b58 引入的回归。

日志给的证据很干脆：

- 失败的那一版，`[fsd] ramdisk mounted: 24 files` 这行**完全缺失**，说明 fsd 根本没处理开机的 `QK_FS_INFO`；
- 对照 `[fsd] ring3 fs service: ... self=` 后面的数字：健康启动是 `self=8`（fsd 自己的三条管道拿到 6/7/8），失败启动是 `self=6`——它自己的管道抢到了 4/5/6 号。

于是链条闭合：内核用 `kfile_give_pipe_at(..., 3)` / `(..., 4)` 把请求管道和答复管道安置在 fd 3、fd 4 上；fsd 被放行后先 `sys_sleep(50)` 再建自己的管道，负载一高这 50 ms 不够，`sys_pipe` 先把 4 号占走，内核的答复管道只能退到别的号；fsd 里 `reply()` 是硬写 fd 4（写在自己的管道上），内核永远收不到答复，等满 12 s 判超时。fsd 的 `g_wait_ticks < 3000` 保护也因此绕不过去——它不是"没等到 INFO"，是"永远等不到"。

### 修法：内核先把 fd 安置好，再放程序跑

不靠 sleep 猜时序，改由内核掌握放行权：

- `kernel/sched.c` 新增 `sched_spawn_user_hold(name, entry, stack, cr3, hold)`，`hold=1` 时任务建好但停在 `T_BLOCKED`；新增 `sched_go(i)` 把它放成 RUNNABLE。`sched_spawn_user()` 变成 `hold=0` 的包装。
- `kernel/elf.c` 新增 `elf_load_blob_hold(..., hold)`，`elf_load_blob()` 变成 `hold=0` 的包装。
- `kernel/fsrpc.c`：`fsd` 用 hold 装载 → 安置 `kfile_give_pipe_at(g_req,0,t,3)` / `(g_rep,1,t,4)` → `sched_go(t)`。
- `kernel/netcli.c`：`netd` 同样 hold 装载 → 安置 fd 3/4、代设非阻塞 → `sched_go(t)`。

顺带把 netd 的 `set_nonblock(3,1)` 交接也收进了放行之前，b57 那条"非阻塞被管道交接抹掉"的补丁从此不会再被竞态踩到。

## 四、验证

- 同一 ISO（b58e）连跑 6 次：6/6 通过，`self=8` 六次全一致，`[init] file service ready` 无一缺失，`[https] www.baidu.com 1532~1533 bytes`，`pushed=23~25`、`irq=32~33(line 11)`。
- 正式 `qk-desktop.iso`（23605248 字节）三次冒烟：3/3 通过，`[x509] time parse selftest ... ok`、`[x509] validity: today 2026-12-25, cert 2026-12-25 .. 2027-12-25`、`[init] file service ready`、`[https] example.com 714~715 bytes` 全部正常。
