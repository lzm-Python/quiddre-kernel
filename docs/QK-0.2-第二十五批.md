# QK 0.2 (Basis) 第二十五批：qbrowser.qe —— 第一个第一方浏览器

日期：2026-12-23

## 一、这批的判据

```
[init] qbrowser smoke -> task 7
  Quiddre Browser   0.1.0   qbrowser.qe
  TLS 1.3 / AES-128-GCM / X25519   证书链由内核验签
 ------------------------------------------------------------------------
  地址  https://example.com/

  正在取页 ...

[tls] chain TRUSTED: ok: TEST-ENV alb gateway, NOT a public CA (CN=example.com)
[tls] handshake done, server authentication ok
[http] example.com 888 bytes, status: HTTP/1.1 200 OK

  HTTP 200    888 字节   正文 577 字节
  标题  Example Domain
 ------------------------------------------------------------------------

This domain is for use in documentation examples without needing permiss
ion. This is not a service; avoid relying on it for testing and monitori
ng purposes.
 ------------------------------------------------------------------------
  纯文本渲染 · 标签与脚本已剥离 · 折行 72 列
  example.com 的证书链已通过验签，页面内容未被篡改
```

判据不是"能打开一个窗口"，而是：**取回来的是验过签的真实网页，且正文能读**。

## 二、给 ring3 的第一条网络系统调用

网络栈一直在内核里（b38 e1000/ARP/UDP/DHCP/DNS、b39 TCP、b40 TLS 1.3、b41 证书链）。
浏览器在 ring3，所以必须开口子。加了 **46 号**：

```
https(url, buf, cap) → 正文字节数 / 负错误码
```

- `url` 只认 `https://`，明文 `http://` 直接拒（-1）。**不做成"能连就行"**：
  验签过的页子和没验签的页子长得一样，界面上分不出来，那就干脆不给没验签的。
- 内核侧拆 host/path，调 `tls_https_get()`，整页抄进用户缓冲。
- 失败码：-1 URL 不合法、-5 握手/取页失败、-11 网络没就绪、-12 内存不够、
  -14 用户内存读不了、-22 cap 不合法（1..32768）。

## 三、顺手修掉的四个真 bug

这四条都是"第一版必然踩、但只在这批才浮现"的，不是猜的：

1. **用户 URL 抄越栈顶**：一口气 `vmm_copy_from_user(511 字节)` 会越过栈顶守卫页，
   返回 EFAULT，用户看到的是"取页失败(14)"。改成 32 字节一段、遇到 `\0` 收手。
2. **两个任务同时收网卡环**：`netd` 和 ring3 请求各自调 `net_pump()`，同时改接收环尾，
   结果 DHCP 抢不到应答、ARP 抢不到回包（日志里那些偶发
   `[net] dns: no arp for server`、`[tls] handshake failed` 就是它）。
   `net_pump()` 加一把 `g_pump_busy`，同一时刻只有一个任务收环。
3. **TLS 客户端是单实例静态状态**：一次连接、一份握手上下文、一条证书链，
   自检和取页撞在一起时两块代码写同一份状态，握手完直接 GP 异常。
   `tls_https_get()` 外面套一把粗锁，20 秒拿不到就报 -2，宁可失败也不踩状态。
4. **16 KiB 内核栈不够走完验签**：`syscall → TLS → x509 → ecdsa` 这条链的局部数组
   把栈吃穿，表现为 `iretq` 时 GP、寄存器全是垃圾。任务内核栈加到 64 KiB。

另外 `net_wait_ready(ms)`：DHCP 还没拿到租约时 `net_resolve()` 会静默返回 0，
看起来像"域名不存在"，现在先等网就绪（4 秒）。取页失败还会再试一次。

## 四、浏览器本体（`boot/usr/c/qbrowser.c`，约 700 行）

不是壳子，四段都是自己写的：

- **HTTP 响应解析**：状态行、头区、`transfer-encoding: chunked` 解码、
  `\r\n\r\n` 找正文起点（第一版写成三个字节的 `\r\n\n`，永远找不到）。
- **HTML 掏正文**：标签状态机，`<head>`/`<script>`/`<style>` 整段跳过（正文一个字都不吃），
  `p/div/br/li/h1..h6/tr/table/...` 断行，`td/th` 补空格，`<!-- -->` 跳过。
- **实体**：`&amp;` `&lt;` `&nbsp;` `&mdash;` `&middot;` 等 30 个常用名字，加 `&#20320;` / `&#x4F60;`。
- **排版**：UTF-8 解码，中文按双列宽，按 72 列折行，行首不留空格。

两个坑：`s[i]` 是 `char`，中文首字节 `0xE4` 按有符号是 -28，会被"控制字符丢掉"
那条整段吞掉（表现为一个字都不剩）；`eqi()` 要求两串一起到头，用它认 `<title` 永远
不成立（后面还有 `>`），另写 `eqpre()`。

## 五、主机端单测（`tools/test_qbrowser.c`）

目标机上跑一次要一分多钟，解析层的错不该靠它发现。把浏览器源码原样 `#include` 进来，
给 syscall 打桩，喂真实响应：

```
cc -O1 -Iboot/usr/c -DQB_HOST_TEST -o /tmp/tq tools/test_qbrowser.c
/tmp/tq resp.raw
```

三份用例：example.com 真响应（888/577 字节、标题 Example Domain、正文三行）、
www.baidu.com（JS 跳转页，正文为空——正确行为）、自造中文页（折行 35 汉字/行、
实体与数字实体都还原）。上面第三、四节的四个排版 bug 全是它先抓出来的。

## 六、桌面入口

`dsk.c` 菜单第四项从 `demo.qe` 换成 `qbrowser.qe`（标题「Quiddre 浏览器」），
环形轨道第二个应用同样指向它。终端里也能开：

```
run qbrowser.qe tty https://example.com/
run qbrowser.qe app2 https://example.com/     （app2 = 第二个应用窗口）
```

第一个参数是控制台服务名，不写就默认 `tty`；`log` 是自检模式，直接写串口。

## 七、还没做的（明确不假装做了）

- **图形排版**没有。CSS 盒模型、字体族、图片解码都还没碰，这版是纯文本。
- **输入**没有。地址栏是命令行参数，窗口里不能点链接、不能滚动。
- **明文 http://** 不支持。
- **gzip/deflate** 不认（很多站点会发压缩，现在只能读没压缩的）。
- 网络栈仍在内核里，`netd.qe` 下沉还是路线。
- 证书有效期没查（`kernel/rtc.c` 有 CMOS 实时钟，但没接进 x509）。
