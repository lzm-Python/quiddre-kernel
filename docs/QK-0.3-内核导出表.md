# QK 0.3 内核导出表（b152）：符号解析不再硬编号

上一批虽然让 PE 调到了 `WriteFile`，可 `mono.c` 里是自己写死的：
"`WriteFile` → `pe_writefile`（里面 `mov $1,%eax`）"。这有两个问题：

1. 号写死在用户态。哪天内核把 `write` 挪了号，`mono.qe` 照编照跑，
   调到别的号上去——b150 撞 88 号那次就是这么错的。
2. 内核那张冻结表本身有洞：`2`（exit）、`13`~`17`（set_nonblock、sleep、
   surface、screen_map、screen_release）全是空字符串。`abi_info` 抄出来的
   表里就是 `2 -`、`14 -`，谁看都以为没发过。

这批把两头都补上。

## 一、90 号 abi_find

```
abi_find(name, len) -> 号 | -2（没这个名字） | -1/-22（名字不合法）
```

名字从用户态拷进内核 40 字节栈缓冲再比，跳过空号，全长相等的第一个命中；
没有命中返回 `-2`。表本身还是那份 `g_abi[96]`，冻结规矩不变：只往末尾追加。

同一批把洞填了：`2 exit`、`13 set_nonblock`、`14 sleep`、`15 surface`、
`16 screen_map`、`17 screen_release`、`90 abi_find`。开机自报从
"78 个号已发出" 变成 "82 个号已发出（0..90）"。

`18`~`20` 是废掉的文件系统老调用，号不能复用，仍旧留空。

## 二、QK32 接缝：一张表，一行一个函数

`mono.c` 里新增：

```c
struct qk32_sym { const char *win; const char *qk; unsigned long long stub; volatile int *slot; };
static const struct qk32_sym g_qk32[] = {
    {"WriteFile",   "write", &pe_writefile,   &g_write_nr},
    {"ExitProcess", "exit",  &pe_exitprocess, &g_exit_nr},
};
```

装载时对每个导入项：查这张表拿到 QK 名与桩 → 用 `abi_find` 向内核问号 →
把号写进桩的号槽 → 把桩地址写进 IAT。加一个新函数就是加一行，装载逻辑不动。

桩里的号不再是立即数，而是从数据段读：

```
1002d90 <pe_writefile>:
  8b 05 7e 22 00 00    mov 0x227e(%rip),%eax      # 1005014 <g_write_nr>
  48 89 d6             mov %rdx,%rsi
  4c 89 c2             mov %r8,%rdx
  bf 01 00 00 00       mov $0x1,%edi
  cd 80                int $0x80
  c3                   ret
```

号要是对不上，`abi_find` 那一步就失败，装载器整份拒掉（码 15），
而不是带着一个错号跳进去。

## 三、拒绝规则（三条，都返回 15）

- QK32 表里没有这个 Win32 名；
- QK32 有，但内核冻结表里没有对应的 QK 名；
- 同一个符号前后对出两个不同的号（理论上不该发生，发生了就是表在漂）。

## 四、实测

自检版：

```
[mono] 内核冻结表点名：read=0，write=1，exit=2，sleep=14，map_at=89，abi_find=90，nosuch=-2
[mono] 导入 KERNEL32.dll：WriteFile=write 号 1、ExitProcess=exit 号 2
[mono] IAT 填好 2 项
导入表通了：WriteFile 从 KERNEL32.dll 解析进来，IAT 直接调用
[mono] 入口返回 77
（第二轮：map_at 回 -17、搬地址、重定位后再来一遍，同样 77）
[mono] === 第三轮：导入名改成 WriteFilX，应当被拒 ===
[mono] 符号不认识：WriteFilX（QK32 目前只有WriteFile、ExitProcess）
[mono] 三轮都通过：搬地址、按偏差重定位、导入表填 IAT；不认识的符号被拒
[dsk] 自检总账：4/4 通过，0 失败
```

点名那行是关键：`exit=2`、`sleep=14` 以前查出来是空的（表里没登记），
`nosuch=-2` 证明它不会"总能查到点什么"。正式包 tlsd 自证 94 字节、
首行 `HTTP/1.1 200 OK`；`[abi] ... 82 个号已发出（0..90）`。

## 五、改动清单

- `kernel/sysabi.c`：补 `2/13/14/15/16/17` 与 `90 abi_find` 名字；新增 `abi_find`
- `kernel/proc.c`：90 号分支（拷名字、判长度、转 `abi_find`）
- `kernel/k.h`：`abi_find` 声明
- `boot/usr/c/libc.c` / `libc.h`：`sys_abi_find`
- `boot/usr/c/mono.c`：QK32 表、桩改为从号槽读号、点名自证
- `qk-desktop.iso`：23699456 字节

## 六、还欠的

- `g_abi` 里 `11 svc_register` / `12 svc_connect` 与 `proc.c` 注释里的
  `register` / `connect` 措辞不一致，谁按 "register" 查会落空；
- QK32 只有两个函数，`HeapAlloc`、`CreateFile`、`ReadFile` 都还没有；
- `abi_find` 是线性扫 96 项，装一次程序调用几十次，成本可以忽略，但记在这里。

下一步按原计划：`CreateFile`/`ReadFile` 接 QFS（桩要走服务调用，不再是
一个 syscall 能了事），`HeapAlloc` 要内核先给一块可增长的堆区。
