# QK 0.2 (Basis) 第二十七批：窗口输入通道（键盘、鼠标、滚轮能进应用）

日期：2026-12-24

## 一、这批要解决的事

第二十六批之后，`qbrowser.qe` 已经能取页、解压、翻页，但它只能在启动时把一页画完，
之后就成了死页面：地址栏改不了，页数翻不动，滚轮也不认。

根子不在浏览器，在外壳 `dsk`：窗口协议一直只有"应用 → 窗口写字"这一个方向，
反方向（外壳 → 应用送输入）根本不存在。这批把这条反方向通道建起来，顺带把滚轮补上。

## 二、通道协议

和原来的窗口协议对称：应用自己建管道，注册成 `<svc>.in`，外壳连上这个服务拿到写端。

```
应用：sys_pipe(p) → sys_register("<svc>.in", p[1]) → 自己留 p[0] 读
外壳：sys_connect("<svc>.in") → 得到写端 → 焦点落到该窗口时往里写事件
```

事件编码（单字节开头判别，和 kbdsvc 的键码对齐）：

| 首字节 | 含义 | 后面 |
|---|---|---|
| `< 0x20` | 按键 | 无（0x08 退格 / 0x0A 0x0D 回车 / 0x11↑ 0x12↓ 0x13← 0x14→ / 0x19 PgUp / 0x1A PgDn / 0x1B Esc / 0x18 Alt+Tab） |
| `0x02` | 鼠标按下 | x 低高、y 低高、键号（1 左 2 右） |
| `0x03` | 滚轮 | 增量低字、高字（有符号） |
| `0x0C` | 清屏 | 无（应用要求整帧重画时先清掉行缓冲） |

## 三、改动清单

内核侧：

- `kernel/mouse.c`：IntelliMouse 协商（0xF6 后 200/100/80 三档采样率 + 0xF2 读 id），id 为 0x03 才开 4 字节包；新增 `mouse_wheel()`。
- `kernel/proc.c`：新增 58 号系统调用 `mouse_info()`，bit0 表示滚轮可用。
- `kernel/proc.c`：`sys_write` 对管道写返回 0 时，以前一律当成"缓冲满"去睡，**零长度写会把进程永久挂住**，改成只有 `len > 0` 才睡。这条是这批踩出来的真 bug。
- `kernel/k.h`：`mouse_wheel()` 原型。

用户态：

- `kbdsvc.c`：补 PgUp→0x19、PgDn→0x1A。
- `moused.c`：按 `mouse_info()` 决定 3/4 字节包；4 字节时第 4 字节低 4 位作为滚轮增量，写成 `{3, -z, x, y}` 进 mouse 服务。
- `dsk.c`：
  - `struct win` 加 `in`（送键盘/鼠标的写端），`app_launch` 启动后循环 `sys_connect("<svc>.in")`（最多 120×10ms）并设非阻塞。
  - 焦点判定 `app_focus()`：取最上面一个活着的应用窗口；`app_hit()` 判点击点是否落在客户区（客户区顶 `y+39`）。
  - 键盘：除 Alt+Tab 留给桌面外，焦点在应用窗口时整键转发，桌面的终端不再抢键。
  - 鼠标：滚轮落在应用窗口内 → 发 `{0x03, d 低, d 高}`；左右键按下落在应用窗口内 → 发 `{0x02, x 低高, y 低高, 键号}`，否则仍走桌面原有逻辑。
  - `term_feed` 支持 0x0C 清屏。
- `libc.c/.h`：`sys_mouse_info()`。
- `qbrowser.c`：改成交互式。
  - 取页 + 302 跟随 + 解压收进 `fetch_page()`；渲染用"抓帧"模式，先把整页写进 `g_frame` 再按行发窗口，属于同一套排版代码，不重复实现。
  - `draw()` 整帧重画：标题行、地址栏（光标 `_`）、横线、正文、页脚（`from~from+pg / 共 total 行`）、按键提示。
  - 事件循环：回车取页（地址没写 scheme 自动补 `https://`）、退格删字符（按 UTF-8 整字回退）、Esc 清空、PgUp/PgDn ±16 行、方向键 ±3 行、滚轮 ±3 行、可打印字符追加。
  - 地址栏不再是"永远拼在旧地址后面"：进来第一个字符先把"当前页地址"清掉（`g_fresh`），否则在 example.com 上打 example.org 会变成 `example.com/example.org`。

## 四、验证

窗口里的字在 headless 下看不见，所以验证走"外壳直接往 `<svc>.in` 灌一串字节"，
再看浏览器的串口回显：

```
[dsk] key 0..10 -> "example.org" 逐键
[dsk] key 11    -> 0x0a
[web] 回车
[tcp] connected 104.20.26.136:443
[tls] clienthello 188 bytes / serverhello ok, suite 1301
[tls] certificate chain: 2 cert(s), leaf key ECDSA
[tls] chain TRUSTED: ok ... (CN=example.org)
[rc] 0                      ← 取页成功，新页已排版重画
[dsk] key 12/13 -> 0x1a      [web] PgDn ×2 → 整帧重画
[dsk] key 14    -> 0x11      仅滚动 3 行
```

主机侧 `tools/test_qbrowser.c` 仍全绿（URL 拼接 6 例、解压 4 例，失败项 0）。

## 五、没做到 / 已知边界

- **真键盘链路没在 headless 下验证过**：QEMU `-monitor` + `sendkey` 在 `-display none` 下送不进 guest，kbdsvc 一个扫描码都收不到，所以"kbdsvc 的 0x19/0x1A → dsk 转发"这段只做了代码，缺实测。已实测的是"dsk 写 `<svc>.in` → 应用收到"。
- 滚轮在 QEMU 里 id 报 0xfa（没有 IntelliMouse 扩展），`wheel off`，滚轮包路径同样只做了代码。
- 焦点规则目前是"最上面那个活着的应用窗口"，还没有真正的焦点切换（点谁谁得焦点的动作也没做，点击只转发给已聚焦窗口）。
- 每按一个字符都整帧重画，窗口 620x380 只显示尾部，连打字符串时观感偏重，留给排版批一起优化。
