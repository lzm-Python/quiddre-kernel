# QK 0.3 从盘上装 exe（b155）：不再只认内置样本

前四批的 PE 是编进 `mono.qe` 的字节数组。这一版把它拆开：盘上放一个 `demo.exe`，
`mono` 按名字把整份文件读出来（1 MiB 缓冲，每次 3000 字节连着读），再交给装
载器。顺便补了 PE 列目录那一套：`FindFirstFileA` / `FindNextFileA` / `FindClose`。

## 一、目录：QK_FS_LIST 的文本要解析

`fsd` 的 `QK_FS_LIST` 回的不是结构体，是一段文本，一文件一行 `名字 大小\n`。
mono 收到后解析进 `g_list[32]`（`name[40]` + `size`），超过 32 项就停：

```
fault.qe(9088)、hello.qe(9104)、spin.qe(8904)、readme.txt(857)、demo.exe(3072)、fsw.qe(20888)
```

`FindFirstFileA(pattern, data)` 只认第一项就拉一次目录，返回伪句柄 `0x300`；
`FindNextFileA` 往后走一格；`FindClose` 清表。填的是 `WIN32_FIND_DATAA`（320 字节）：
属性在 0（`FILE_ATTRIBUTE_ARCHIVE 0x20`）、大小在 28/32（high/low）、文件名在 44。
`pattern` 这一版不筛，给什么都列全部——真要通配得再写匹配。

顺手把 fs 的收发抽成 `fs_req()`：一条请求自带答复管道（b153 那套），
`fs_read_at` / `fs_list` 都走它，读路径与列目录不再各写一遍。

## 二、按名字装盘上的 exe

`read_all(name, dst, cap)` 循环 `fs_read_at`（`fsd` 单次上限 3000），直到读不满为止。
缓冲是 `sys_mmap(1 MiB, 7)`，装完 `sys_munmap` 还掉。

第四轮就是这条链：`fs_list` 列一遍 → `read_all("demo.exe")` → `load_image(buf, n, 0)`。
`demo.exe` 与内置样本不是同一份：前缀串不同（「DEMO.EXE 从盘上跑起来：」）、
写盘名字不同（`demo_out.txt`）、入口返回 0 而不是字节数。所以日志一眼能看出装的是哪份。

`Makefile` 里多一条规则把 `demo.exe` 生成到 `build/uc/`，再 `--add demo.exe:` 进
`build/qfs.img`，开机就在盘上。

## 三、撞出来的真 bug：拒绝路径没还镜像

第一版跑完，第四轮 `map_at` 回 `-17`，落到了匿名映射区。原因不在第四轮：
**第三轮"整份拒"（导入名不对，码 15）发生在镜像已经映射之后，直接 `return 15` 就走了，
那 5 页一直占着 `0x140000000`**，于是第四轮的首选基址拿不到。

修法是给装载器一个统一的出入口：

```c
static unsigned long long g_img;
static unsigned long g_img_len;
static int bail(int code) {          /* 任何一条失败路径都从这里出去 */
    if (g_img) { sys_munmap((void *)g_img, g_img_len); g_img = 0; }
    return code;
}
```

映射成功那一刻登记 `g_img`，函数里所有 `return N` 改成 `return bail(N)`，
原来结尾那次 `sys_munmap` + `return 0` 也收进 `bail(0)`。改完第四轮回到偏差 0 的
首选基址，一次就对。

## 四、实测

```
[mono] 目录 32 项：fault.qe(9088)、hello.qe(9104)、spin.qe(8904)、readme.txt(857)、demo.exe(3072)、fsw.qe(20888)
[mono] 盘上读到 3072 字节
[mono] 装载到 0x140000000（首选 0x140000000，偏 0 字节）
[mono] 跳到入口 0x140001000
DEMO.EXE 从盘上跑起来：
QK 0.2 (BASIS) - QUIDDRE VEK OS, KERNEL LINE
...
[mono] 落盘 26 字节 -> demo_out.txt
DEMO.EXE 写盘并回读：
DEMO WROTE THIS FROM DISK
[mono] 入口返回 0，镜像 20480 字节这就还掉
[mono] 第四轮装的是盘上那份，不是内置样本
[dsk] 自检总账：4/4 通过，0 失败
```

前三轮照旧（29 / 29 / 被拒）。正式包 tlsd 自证 1368 ms、94 字节、`HTTP/1.1 200 OK`。
ISO 23717888 字节。

## 五、留下的口子

- `pattern` 不筛，`FindFirstFile("*.txt")` 也列全部。
- 目录最多 32 项，超过就看不到了（`fsd` 那边最多回 3100 字节文本）。
- 只认 `demo.exe` 这个名字写死；`sys_args` 还没接，`mono.qe xxx.exe` 带不动。
- 真编译器的产物还没跑过：这台机器上没有 mingw，`demo.exe` 仍是 `tools/mkpe.py` 手写的
  PE。要跑 mingw 的 exe，还得补 `GetStdHandle`、`msvcrt` 那套导入。
