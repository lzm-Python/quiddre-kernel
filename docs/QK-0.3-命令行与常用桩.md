# QK 0.3 · 命令行与常用桩（b158）

b157 之后，代码能走 IAT 了，但 mono 只会按写死的顺序跑五、六轮：`demo.exe`、`real.exe`、
`real3.exe` 都是代码里点名的。`sys_args`（27 号）在内核里躺着，一直没接。
这一批把它接上，并补上真程序一开局就会问的那十几个 KERNEL32 名字。

## 一、命令行：首词是 *.exe 就装它

`kshell` 的 `run FILE [ARGS]` 本来就把整行交给 `spawn_image`，内核存在任务块里
（`sched_set_args`）；27 号 syscall 只是把它拷回用户态，返回字节数。

mono 的 `main` 开头改成：

- `sys_args(g_argbuf, 90)`，首词以 `.exe`/`.EXE` 结尾就认定是"点名装"；
- 整行抄进 `g_cmdline`（`GetCommandLineA` 交出去的就是这一行），置 `g_cmdline_fixed`；
- `run_from_disk(名字)`，装完就 `return`，不跑后面那六轮自检。

没点名（init 拉起、参数为空）就走原路。`run_from_disk` 里补一句：没有点名时把
`g_cmdline` 覆盖成当前装载的那个名字——真程序的 `GetCommandLineA` 至少不该是空串。

**怎么自证而不靠手敲**：自检态没有 shell，但 mono 可以把自己再拉一个——

```
读盘上的 mono.qe（25080 字节）-> sys_spawn_image(img, len, "real4.exe")
```

子任务跑的是同一个 mono，`sys_args` 读到 `real4.exe`，于是真的走"命令行点名装"那条岔路。
这不是模拟：参数过的是内核的 `spawn_image` -> `sched_set_args` -> 27 号 syscall 全链路。

## 二、第二拨桩：十五个名字，零个新 syscall

| Win32 | 落到哪 |
|---|---|
| `GetStdHandle` | -10/-12 给 1，-11 给 2 |
| `WriteConsoleA` | 同 `WriteFile` 的标准输出 |
| `Sleep` | `sys_sleep` |
| `GetTickCount` | `sys_uptime`（毫秒） |
| `VirtualAlloc` / `VirtualFree` | `sys_mmap` / `sys_munmap`，页对齐 |
| `GetCommandLineA` | `g_cmdline` |
| `GetModuleHandleA` | 当前镜像基址 `g_img` |
| `GetLastError` / `SetLastError` | 一个 `int` |
| `lstrlenA` | 自算 |
| `ExitThread` | `sys_exit` |
| `GetProcessHeap` / `HeapAlloc` / `HeapFree` | 128 KiB bump 堆，Free 只当收到 |

全部走 `QK32_CALL`（回 C 里办），一行的 `qk` 字段只作显示名，不去内核冻结表查号。
所以内核的 `g_abi[96]` 一个字没动。

## 三、三个坑

**坑一：`-11` 到手变成 4294967285。** `nStdHandle` 是 DWORD，
`STD_OUTPUT_HANDLE = 0xFFFFFFF5`；gcc 按 32 位传，桩里读成 64 位 `long`，高位是零，
看着像个正整数。第一版拿它比 `n == -11` 永远不成立，`GetStdHandle` 回 0，
接着 `WriteConsoleA` 落到"既不是 1/2 也不是文件句柄"的兜底分支，返回 0，
**一整行都没打出去**，但程序照样返回 0——看起来像"跑了但没说话"。
修法是先 `int s = (int)n;` 再比。

**坑二：`GetCommandLineA` 起初是空串。** init 拉起 mono 时没有参数，
`g_cmdline` 一直是 `""`，于是 real4 打出 `GetCommandLineA = ""`、`lstrlenA = 0`。
补了"没点名就用当前程序名"，还发现第四轮跑过 `demo.exe` 之后名字就不更新了，
又加 `g_cmdline_fixed` 区分"命令行给了整行"和"按当前名字兜底"。

**坑三：512 字节的缓冲把中文撑爆。** real4 用一个 `g_buf[512]` 攒输出，
`pc()` 到上限就静默丢字符——中文一个字三字节，攒到 `VirtualAlloc` 那一段正好顶满，
于是"写 0x514b4d4f4e4f 读回 … 校验过"整段消失，而后面 `VirtualFree` 又出现了，
看上去像"校验逻辑被优化掉了"。扩到 1400 并在关键处提前 `flush`。
（顺带一个假坑：第一次排查时 grep 的关键词里没有"写"和"校验"，那两行其实一直在日志里。）

## 四、判据

自检版（`/tmp/m158_5.log`）：

```
[mono] spawn_image -> 14
[mono] 命令行点名装：real4.exe
[mono] 导入 KERNEL32.dll：ExitProcess=exit 号 2、GetCommandLineA=mono:cmdline（mono 内实现）、…
[mono] IAT 填好 10 项
REAL4.EXE 走 IAT 调了一整套 KERNEL32 桩
  Sleep(30) 之前 4703 ms，之后 4733 ms，差 30 ms
  VirtualAlloc 一页 -> 0x4100000
  写 0x514b4d4f4e4f 读回 0x514b4d4f4e4f 校验过
  VirtualFree 还掉了
  GetModuleHandleA(0) = 0x140000000
  GetCommandLineA = "real4.exe"
  lstrlenA 量的长度 = 9
REAL4.EXE 收工
[mono] 子任务 14 收尸结果 3584 退出码 0
```

父进程继续跑第五、六、七轮，第七轮再装一次 `real4.exe`（这次没点名，
`GetCommandLineA` 兜底成 `real4.exe`），末尾 `ExitProcess` 带走 mono。

`real4.exe` 8170 字节、六段（多出 `.bss` 544 字节，raw 0）、10 项导入、59 条 DIR64。

正式包：`[tlsd] 开机自证（第 1 次）：example.com 取回 94 字节，1466 ms，
首行「HTTP/1.1 200 OK」`。自检 4/4。ISO 23724032 字节（mono.qe 变大，QFS 内容跨了扇区）。

## 五、现在能跑什么

一个不依赖 CRT 的 Win32 程序，只要用到上面这 23 个 KERNEL32 名字，就能在 QK 里
从盘上装起来、走 IAT 调到位、按命令行参数分支、用 `VirtualAlloc` 要内存、
`Sleep` 真睡、`GetTickCount` 看时钟、`ExitProcess` 干净退出。
离"跑 msvcrt 出来的程序"还差 CRT 那几十个初始化函数、TLS 目录和异常表。
