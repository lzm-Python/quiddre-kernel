# QK 0.2 (Basis) 第三十批：浏览历史与书签落盘（外壳当文件代理）

日期：2026-12-24

## 一、这批补的东西

第二十九批把会话做出来了，但历史只在内存里：关掉窗口就清零，书签根本没有。
这批把这两样落成 QFS 上的两个文件：`browser.hist` 和 `browser.bmk`。

麻烦在权限：写 QFS 必须带管理员键，而 `g_admin` 只有外壳 `dsk` 手里有
（`sys_fs_key()` 开机取，不是登录态）。浏览器是普通进程，自己调 `FS_OP_WRITE`
一律 `-13 (EACCES)`。

所以走"外壳当代理"：`dsk` 开一对管道挂成 `dsk.rq` / `dsk.rp` 两个服务名，
浏览器连上去发请求，外壳替它调 `fs`。浏览器只管收字节，密钥不出外壳。

## 二、代理协议

请求头 + 变长体，两边结构逐字节对齐：

```c
struct proxreq { unsigned int op, len; char name[40]; };   /* op 1 读 2 写 */
struct proxrep { int status; unsigned int len; };          /* status 0 才跟体 */
```

- 请求：先写 48 字节头，`len > 0` 时再写最多 16 KiB 的内容（按 1024 分块）。
- 答复：先写 8 字节头；`status == 0 && len > 0` 时再跟数据。
- `dsk` 侧是两段状态机（`prox_poll()`）：先凑齐头，`len == 0` 立即处理；
  否则收体，收满再处理。每轮主循环最多读 8 次、每次 256 字节，读端非阻塞，
  不拖累桌面重绘。

`prox_do()`：op 2 走 `fs_call2(FS_OP_WRITE, …, g_admin, …)`，op 1 走
`fs_call(FS_OP_READ, …)`。顺带的好处是：这套协议和 `fsd` 的 `fsreq/fsrep`
形状一样，将来抽公共头时可以直接合成一套。

## 三、两个真 bug（这批最花时间的部分）

### 1. 名字服务槽位只有 8 个

`kernel/file.c` 里 `#define SVC_SLOTS 8`。b47 之前已经有 `fs.req`、`fs.rep`、
各窗口的 `appN`，再加 `dsk.rq`/`dsk.rp` 正好把 8 个用光。浏览器随后注册
`app3.in`（它的输入通道）拿到 `-2`（没有空槽），自己关掉两个 fd 继续跑。

表现极具误导性：**窗口能画、网络能取页，但键盘一个字节都进不来**，
外壳侧 `wins[WIN_APP2].in` 一直是 `-1`。看起来像"外壳连不上应用"，
实际是名字表满了。

改成 `SVC_SLOTS 24`，留出余量。这条也是给后面 `netd.qe` 下沉铺路：
服务名只会越来越多。

### 2. 管道端点方向挂反了

`sys_pipe(a)` 给的 `a[0]` 是读端、`a[1]` 是写端，而 `sys_register` 挂出去的那端，
`sys_connect` 过来的客户端拿到的**是同一种端点**，不会自动翻面。

所以答复管道必须把**读端**挂成 `dsk.rp`，外壳自己留写端往里写：

```c
sys_register("dsk.rp", b[0]);   /* 客户端读答复 */
g_pqw = b[1];                   /* 外壳写答复 */
```

原来写成挂 `b[1]`、自己留 `b[0]`，客户端拿到的是写端，读永远是 0 字节。
症状是：请求都到了、`fs` 调用也成功（`rc=0`），但浏览器侧
"答复只有 0 字节"，一律报 `-7`（答复头没收全）。

对比一下 `fs.req`/`fs.rep` 就明白：`fsd` 挂的也是"客户端要的那一面"。

### 3. 开机头几秒盘还没就位

`fsd` 开机先挂 ISO 里的内存盘（只读，`-30 EROFS`），过几秒才切到真硬盘。
浏览器在桌面起来的那一刻就去读历史，正好撞在这段窗口里：
读是 `-4 (ENOENT)`、写是 `-30`，什么都不成。

客户端加一层 `px_call_wait()`：遇到 `-30` / `-4` 就 80 ms 一次重试，最多 30 次
（约 2.4 s）。换成别的错误码立刻返回，不白等。

代价是：盘上真的没有 `browser.bmk` 时，开机要多等 2.4 s 才继续取首页。
这一版认了，比"读不到就当没有"更稳。

## 四、文件格式

两个文件都是纯文本，一行一条，方便人肉看和手工改：

- `browser.hist`：每行一个地址。启动时 `hist_load()` 读回，写满 32 条按老规矩淘汰最老。
  每次 `hist_push()` 结束就 `hist_save()`，不做"退出时统一写"——这类系统没有可靠的
  退出路径，随时可能断电。
- `browser.bmk`：`地址\t标题`，每行一条，上限 24 条。`bmk_add()` 去重（同地址不重复加）。

## 五、界面

- `Alt+B`（`0x10`）：把当前页存进书签，页脚回执。
- `Alt+L`（`0x0E`）：打开书签列表页 `about:bookmarks`。
- 列表页不走 HTML，直接拼 frame：标题行、`Tab 选中，回车打开；Alt+B 存当前页`、
  横线，然后每条两行（`n. 标题` + 缩进后的链接色地址）。条目同时登记进
  链接表，Tab/回车照常能跳。
- 窗口第二行在列表页时显示"本机书签 · browser.bmk"，离开列表页自动还原。

`kbdsvc.c` 的 Alt 组合扩到 t/w/b/l 四个。

## 六、验证（QEMU + 一块可写盘）

ISO 内存盘只读，所以验证落盘要额外挂一块盘：

```
qemu-system-x86_64 … -cdrom qk-desktop.iso \
  -drive file=/tmp/qfsdisk.img,if=ide,format=raw
```

盘用 `build/qfs.img` 复制一份——它本身就是一份带 23 个文件的 QFS。
`fsd` 先挂内存盘、随后枚举到 IDE 主盘并切到 `ata` 后端：

```
[fsd] ramdisk mounted: 23 files, 32768 sectors
[fsd] ata mounted: 23 files, total=32768 data=128
```

同一块盘连续启动两次，第二遍读回第一遍写的历史：

```
第一次  [web] hist_save n=21 → hist_rc=0
        [web] hist_save n=41 → hist_rc=0
第二次  [web] hist_load n=41          ← 上一遍存的两条回来了
        [web] hist_save n=62 → hist_rc=0
第三次  [web] hist_load n=123         ← 三遍各 push 一条，量对得上
        [web] bmk_frame n=1           ← Alt+B 存的那条书签读回来了
```

键位仍用"外壳往 `app3.in` 灌字节"验证（QEMU `sendkey` 在 `-display none` 下进不了 guest）：

```
键入 example.org → 回车 → 取页
0x10 (Alt+B)     → browser.bmk 写入 35 字节
0x0E (Alt+L)     → about:bookmarks，1 条
0x1E (F5)        → 刷新
```

## 七、没做到 / 边界

- **`browser.hist` / `browser.bmk` 只认硬盘**。ISO 内存盘（`g_backend == 2`）是只读的，
  `fsd` 明确返回 `-30`；纯光盘启动时这两个文件永远存不下来，等于回到"只存内存"。
- 历史只存地址，不存标题、时间、访问次数；没有"清空历史"的入口（得手工删文件）。
- 书签只能加不能删、不能改标题、没有文件夹层级；上限 24 条。
- 书签列表页不能翻页（超过一屏的部分靠 PgDn 滚，不做分栏）。
- 没有"最近访问"页，也没有自动补全——历史目前只是备份，还没回灌到地址栏。
- 代理协议还是 `dsk.c` 里的私有实现，`fsreq/fsrep` 也没抽公共头，两个文件形状一样
  但各写各的一份；下一批值得合并。
- 会话恢复只恢复地址列表，当前停在第几页不恢复（`g_hpos` 不落盘）。
