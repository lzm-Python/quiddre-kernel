# QK 0.3 · 手拼 import library（b157）

b156 证明 GNU ld 能把 gcc 编出来的 ELF 目标直接链成 PE32+。但那份样本是自写
`int 0x80` 包装，绕开了导入表——一句 `WriteFile` 也没从 KERNEL32 走过。
真 Windows 程序不是那么写的：它 `call [IAT]`，IAT 里的地址要加载器填。
要把这一步做实，就缺一样东西——**import library**。

## 一、装不上的东西

- `sudo apt-get install gcc-mingw-w64-x86-64`：`Unable to locate package`。
- `apt-get update`：全 503，挂在 192.168.254.x 内网代理上。
- 没 `dlltool`，而 dlltool 正是造 import library 的正规工具。

import library 的本质并不神秘：一个 ar 归档，每个成员是普通目标文件，
只是段名带特殊后缀，链接器按后缀把它们拼进 `.idata`：

| 段 | 装什么 |
|---|---|
| `.idata$2` | 20 字节导入描述符（ILT / 时间戳 / 前转 / DLL 名 / IAT 的 RVA） |
| `.idata$4` | ILT 项，8 字节，指 `.idata$6` |
| `.idata$5` | IAT 槽，8 字节，同上（运行时被加载器改写成真函数地址） |
| `.idata$6` | hint + 函数名 |
| `.idata$7` | DLL 名 |

手摆这些段、还要把描述符里的 RVA 用重定位拼对，能做但脆。

## 二、反着来：让 ld 自己吐

`ld` 的 PE 后端本来就有两个开关：`--dll` 造 DLL，`--out-implib` 顺手吐 import library。
所以要造 import library，不必先有真 DLL——**造一个只有导出表的空壳 DLL 就行**：

```
gcc -c -fno-pic -o k32.o tools/petest/fake_k32.c
objcopy -R .comment -R .note.gnu.property -R .note.gnu.build-id -R .eh_frame k32.o k32b.o
ld -m i386pep --dll --export-all-symbols --out-implib build/uc/libk32.a \
   -o build/uc/KERNEL32.dll build/uc/k32b.o
```

`tools/petest/fake_k32.c` 只有两个空实现（`WriteFile`、`ExitProcess`），从不运行。
`--export-all-symbols` 让 ld 把它们全写进导出表，`--out-implib` 随即按导出表
生成标准 import library。`nm` 看到的正是 dlltool 那套：

```
__imp_WriteFile   I   .idata$5
WriteFile         T
_head_KERNEL32_dll / .idata$2 / .idata$4 / .idata$6 / .idata$7
```

假 DLL 必须删 `.comment` / `.note.*`，否则又踩 b156 那个「段在 ImageBase 之外」。
（不删只会warning，但赘段会带进镜像。）

## 三、源码侧怎么等价于 `__declspec(dllimport)`

`dllimport` 干的事只有一件：对 `WriteFile` 的引用不直接 call，而是先从
`__imp_WriteFile`（IAT 槽）取地址再间接 call。gcc 在 Linux 上不认 `__declspec`，
那就手写这一步：

```c
extern void *__imp_WriteFile;
((fn_writefile)__imp_WriteFile)((void *)1, msg, n, &w, 0);
```

`__imp_WriteFile` 的符号值就是 `.idata$5` 里那一格的地址，链接器把它填成
`0x140003040` 这类 RVA；槽里初始放的是 `.idata$6` 的地址，运行时被换掉。

## 四、撞上的坑：ABI 对不上，一句也没打

第一轮跑出来是这样的：

```
[mono] IAT 填好 2 项
[mono] 跳到入口 0x140001000
[user] mono exit(0)
```

`ExitProcess` 到了，`WriteFile` 静悄悄。原因是**两套 x64 调用约定**：
mono 的 Win32 桩（`pe_writefile` 裸函数蹦床）按微软约定从 `rcx/rdx/r8/r9` 取参，
因为真 PE 就是那么调的；而 gcc 在这台机器上只会 SysV（`rdi/rsi/rdx/rcx`）。
于是 `h` 拿到的是第四个参数 `&w`（一个栈地址），桩判定"不是 1/2 也不是文件句柄"，
返回 0，什么都不写。`ExitProcess` 那头 `rcx` 恰好是 0，才打印出 `exit(0)`。

修法在调用点标 `ms_abi`，gcc 会老老实实把参数搬到微软寄存器：

```c
typedef int (__attribute__((ms_abi)) *fn_writefile)(void *, const void *, unsigned, unsigned *, void *);
```

反汇编确认：`mov $1,%ecx`、`movabs msg,%rdx`、`mov %rax,%r8`、`lea &w,%r9`、
第 5 个参数压栈。桩那边不用动一个字——它本来就是为真 PE 写的。

## 五、判据

自检版日志（`/tmp/m157_2.log`）：

```
[mono] === 第六轮：真导入库 + IAT ===
[mono] 盘上读到 5297 字节
[mono] 导入 KERNEL32.dll：ExitProcess=exit 号 2、WriteFile=fsd:write（mono 内实现）
[mono] IAT 填好 2 项
REAL3.EXE 走 IAT 调的 WriteFile，真链接器 + 真导入库
[user] mono exit(0)
[dsk] 自检总账：4/4 通过，0 失败
```

`real3.exe` 5297 字节、四段 `.text/.rodata/.idata/.reloc`、`.idata` 140 字节
（描述符 20 + ILT 16 + IAT 16 + hint/name 24 + DLL 名 14 + 收尾若干），
导入两项、DIR64 重定位 4 条（两条 msg 地址、两条 `__imp_*`）。

第五轮 `real.exe` 这一版改成写完就返回、不再 `exit`，好让第六轮跑得上；
判据变成 `[mono] 第五轮返回 0`。

正式包（无 `SELFTEST`）：`[tlsd] 开机自证（第 1 次）：example.com 取回 94 字节，
1370 ms，首行「HTTP/1.1 200 OK」`。ISO 23717888 字节（QFS 定长 16 MiB，盘里多一份
5297 字节的 `real3.exe` 不改 ISO 体积）。

## 六、这一步真正意味着什么

b151~b156 的样本都是"我造 PE、我自己认得出"；b157 之后是
**gcc 编出来的、经标准 import library 链接、靠 IAT 调 KERNEL32 的代码，
在 QK 里跑起来并打出字**。也就是 MONO 兼容层开始能吃"别人编的 Windows 程序"
这条路上的第一段：编译器是真的，链接器是真的，导入表结构是真的，
ABI 也终于是真的微软约定。
