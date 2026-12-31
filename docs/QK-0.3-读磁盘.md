# QK 0.3 读磁盘（b153）：PE 从 QFS 里把文件读出来

b152 之前，`mono.qe` 能装 PE、能填导入表，但样本只会自己 `int 0x80` 写串口。
这一版让它按 Windows 的方式读文件：`CreateFileA` → `ReadFile` → `CloseHandle`，
盘上的 `readme.txt` 读进 PE 自己的缓冲区，再由 `WriteFile` 打到串口。

## 一、协议上多出来的那条管道

`fs.req` 是单向的，答复只能走 `fs.rep`。而 `fs.rep` 只有一条（`g_urep`），
桌面（`dsk.qe`）和 mono 同时挂着请求时，谁先读谁就把别人的答复拿走。

第一轮就撞上了：第二轮 `ReadFile` 返回 `-31`。`-31` 在 `fsd.c` 里只有一个出处——
`QK_FS_CFG` 分支的 ENOSPC（盘上没有留给设置的尾巴）。也就是说，mono 读到了
**桌面存设置那条请求的失败答复**。同时日志里第二次出现 `connect "fs.req" -> fd 3`，
正是桌面自己第一次连文件服务。

修法是让答复各走各的：客户端在发请求之前，先开一条自己的管道，
用 9 号 `sendfd` 把写端交给 `fsd`；`fsd` 拿这条管道答复本次请求，用完就关。
老客户端不送管道，就还是写在 `g_urep` 上，两边都不断。

配套改了一处内核：10 号 `recvfd` 原来在"没有待收句柄"时无条件阻塞。
`fsd` 每轮都要探一次有没有客户端送答复端，屏在那里整条服务循环就停了。
现在非阻塞管道上直接返回 `-11`（`kfile_nonblock` 一查就知道）。

## 二、样本

`tools/mkpe.py` 第四版：

| 段 | RVA | 内容 |
| --- | --- | --- |
| `.text` | 0x1000 | 机器码，全 RIP 相对寻址 |
| `.reloc` | 0x2000 | 一条 DIR64，指向 `.data` 的 `p_prefix` |
| `.idata` | 0x3000 | `KERNEL32.dll` 五个导入 |
| `.data` | 0x4000 | 读缓冲、变量、前缀串、文件名 `readme.txt` |

`size_image` 0x5000，样本 2560 字节。`.data` 里布局：`BUF_OFF 0x00`（256 B 读缓冲）、
`NVAR_OFF 0x100`、`WVAR_OFF 0x104`、`PPFX_OFF 0x108`、`PFX_OFF 0x120`（前缀串
「PE 读到了 readme.txt：\n」）、`NAME_OFF 0x160`。只有 `p_prefix` 一个指针吃重定位，
其余全是 RIP 相对。

## 三、mono 里的三个调用

QK32 表加了 `kind`：`QK32_SYSCALL`（QK 有对应号）与 `QK32_CALL`（mono 内实现）。
`CreateFileA/ReadFile/CloseHandle` 是后者，三个裸桩从数据段取函数地址，
`sub $8,%rsp` 对齐后 `call`：

- `qk32_createfile(name)`：只记名字与偏移，返回句柄（下标 + 1），满了给 -1
- `qk32_readfile(h, buf, want, &got)`：按当前偏移向 `fsd` 读，单次上限 3000
- `qk32_closehandle(h)`：清表项

`fs_read_at()` 每次调用：`sys_pipe` → `sys_sendfd(g_frq, pp[1])` → 写 60 字节
`qk_fsreq` → 从 `pp[0]` 读 `qk_fsrep` → 再读 `r.len` 字节 → `sys_close`。
`sendfd` 会把源表项置空（所有权进中转槽），所以 `pp[1]` 不用再关。

## 四、实测

自检版（`SELFTEST=1`，23699456 → **23703552 字节**）：

```
[ipc] sendfd: fd 6 handed over on a pipe
[ipc] recvfd: got a handle as fd 6
PE 读到了 readme.txt：
QK 0.2 (BASIS) - QUIDDRE VEK OS, KERNEL LINE
...
[mono] 入口返回 200
[mono] 连读 6 次 readme.txt：成功 6 次，答复各走各的
[mono] 三轮都通过：搬地址、按偏差重定位、导入表填 IAT；不认识的符号被拒
[dsk] 自检总账：4/4 通过，0 失败
```

两轮加载（首选基址落位、搬地址加重定位）都是 200：`ReadFile` 拿到 200 字节，
`WriteFile` 写出去 200 字节。第三轮把导入名改成 `WriteFilX` 仍被拒。
连读 6 次是这版加的第二块自证——共用答复管道时这里必炸，现在 6/6。

正式包：`[tlsd] 开机自证（第 1 次）：example.com 取回 94 字节，1821 ms，
首行「HTTP/1.1 200 OK」`。

## 五、留下的口子

- `fsd` 只认"紧挨着请求之前送来的那个答复端"。客户端送了管道就死掉，这个槽会
  留给下一个请求。真要做稳，得在请求里带序号，`fsd` 按序号对。
- 桌面（`dsk.qe`）还是老写法，答复走 `g_urep`。mono 不再读那条共享管道，
  所以它不会被偷；但两个老写法客户端同时跑，仍然会互抢。
- 单次读上限 3000 字节（`fsd` 的 `serve_user`），大文件得循环读。
