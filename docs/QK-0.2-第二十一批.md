# QK 0.2 (Basis) 第二十一批：网络栈第一段

日期：2026-12-22

## 一、这批要证明的三件事

浏览器要联网，联网先得有网卡。这一批只做链路层到 UDP 之间的部分，判据写死在自检线程里：

1. `[net] dhcp ack 10.0.2.15` —— 网卡认出来了、环建对了、DHCP 四步走通了。
2. `[net] ping gw ok` —— ARP 解析网关、ICMP 回环对得上。
3. `[net] dns example.com = 104.20.23.154` —— UDP 会话、DNS 报文解析都对，且这个 IP 与宿主机
   `getent ahostsv4 example.com` 的结果一致。

实际串口日志（QEMU pc + e1000 + slirp）：

```
[net] nic 8086:100e at 0:3.0 bar0=febc0000
[net] up: mac 52:54:00:12:34:56 link=1
[net] dhcp ack (server skipped offer) 10.0.2.15
[net] addr 10.0.2.15/255.255.255.0 gw 10.0.2.2 dns 10.0.2.3
[net] ping gw ok
[net] dns example.com = 104.20.23.154
[net] dns www.baidu.com = 182.61.200.110
[net] rx=6 tx=6
```

## 二、网卡：e1000（82540EM 家族）

`kernel/net.c`，只写一份驱动，认 Intel 的 82540/82545/82574/I21x 一组 ID；认不出来才退到
"Intel + class 02" 的兜底。Realtek 故意不认——没有实现就别假装支持。

- BAR0 必须是内存空间，`vmm_map_mmio()` 映 64 KiB（寄存器最多到 0x5404，够用），PCD 关缓存。
- 复位走 `CTRL.RST`，等位自清；然后 `SLU | ASDE` 拉起链路。
- 中断全关（`IMS=0`，读 `ICR` 清账），纯轮询。单核、没别的活，轮询比配 IOAPIC 路由省事。
- 收环 32 项、发环 32 项，每项各占一整页（2 KiB 只用前半），描述符 16 字节，`_Static_assert` 盯着。
- MAC 从 `RAL0/RAH0` 取，全零直接判失败，不猜 EEPROM。

实测第一个坑：QEMU 精简安装的 `share/qemu` 里没有 `efi-e1000.rom`，`-nic user,model=e1000`
会直接起不来。正确起法是关掉 option ROM：

```
qemu-system-x86_64 -M pc -m 256M -cdrom qk-desktop.iso \
  -netdev user,id=n0 -device e1000,netdev=n0,romfile= \
  -serial file:/tmp/net.log -display none -monitor none -no-reboot
```

## 三、DHCP：slirp 不按五步走

第一版严格按 DISCOVER → OFFER → REQUEST → ACK 写，结果 QEMU 里一直 `no offer`。
把收到的报文打出来才看清：slirp 对 DISCOVER 直接回 **DHCPACK**（option 53 = 2），没有 OFFER。

处理方式不是给 slirp 打补丁，而是把状态机放宽：任何一帧带 `type=2` 且 `yiaddr` 非零，就当作
租约成立，跳过 REQUEST。真实路由器给 OFFER 的路径原样保留。日志里那句
`(server skipped offer)` 就是这个分支。

顺带定下的：`xid` 由 tick 混淆得到、广播标志置位、选项 55 只问 1/3/6（掩码/网关/DNS），
掩码缺失退 /24，网关缺失退 `x.x.x.1`，DNS 缺失退网关。

## 四、ARP / ICMP / DNS

- ARP 表 8 项环形覆盖，无老化（等真有长连接需求再加）。
- ICMP 只认 echo reply，identifier 固定 `0x514B`（"QK"），序号对得上才算数。
- DNS 只问 A 记录，处理名字压缩指针（0xC0），CNAME 跳过继续找 A；源端口用 40000+ 段，
  免得跟将来的客户端会话撞。
- UDP 校验和发 0（IPv4 允许），IP 头校验和照算；带 DF 位，不做分片——收到分片直接丢。

## 五、位置与下一步

这一层现在住在内核里，这是有意的临时安排：先把线打通，把协议写对。

- 下一批：TCP（三次握手、序号/确认、重传、滑动窗口、FIN），这是 HTTP 的前提。
- 再下一批：整段搬到 ring3 的 `netd.qe`，内核只留"给我一块 MMIO + DMA 页"的能力，
  跟 `fsd.qe` 那次搬家同一个路子。
- 再往上才是 TLS 与 `qbrowser.qe`。

## 六、这批明确没做

- TCP：一个字节都没有。
- IPv4 分片重组、ICMP 其它类型、ARP 老化、多网卡、IPv6。
- 中断收包：现在是轮询，等 `netd.qe` 下沉时一并改成中断 + 唤醒。
- 真实硬件的 PXE/option ROM 兼容性：只在 QEMU 的 e1000 上验证过。

## 七、随包带入

`boot/usr/c/dsk.c` 里工作和未提交的浅色换算（`lc()`，按亮度翻转并压饱和度）一起进了这一批，
因为它已经编进同一张 ISO，分开提交会让源码和镜像对不上。
