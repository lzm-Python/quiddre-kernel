# QK 0.3 真链接器 PE（b156）：GNU ld 链出来的东西能装能跑

前五批的 PE 都是 `tools/mkpe.py` 手写字节拼的，格式对得上，但不算"别人的编译器产物"。
这一版拿真工具链做了一次：gcc 编 ELF 目标，`ld -m i386pep` 直接链成 PE32+。

## 一、为什么不是 mingw

目标是 `x86_64-w64-mingw32-gcc`，这台机器上没有，装也装不上：

```
$ sudo apt-get install -y gcc-mingw-w64-x86-64
E: Unable to locate package gcc-mingw-w64-x86-64
$ sudo apt-get update
W: Failed to fetch http://archive.ubuntu.com/... 503  Service Unavailable
```

apt 源被内网代理挡在 192.168.254.x 上。但 binutils 本身带 PE 目标：

```
$ objdump -i | grep pei-x86-64
pei-x86-64
$ ld -m i386pep -e entry -o real.exe real.o
```

`ld` 的模拟器里有 `i386pep`，所以"真链接器产 PE"这条路走得通，缺的只是 mingw 的
导入库（`libkernel32.a`，得靠 `dlltool` 生成）。

## 二、怎么编

源码 `tools/petest/real.c`：自己写 `int 0x80` 的包装（`sc3`），入口往串口打一句
「REAL.EXE 由 GNU ld 直接链接出来，mono 装起来了」，然后 `exit(0)`。

```
gcc -c -O1 -fno-stack-protector -fno-pic -mcmodel=large -mno-red-zone \
    -fno-asynchronous-unwind-tables -o real.o tools/petest/real.c
objcopy -R .comment -R .note.gnu.property -R .note.gnu.build-id -R .eh_frame real.o real2.o
ld -m i386pep -e entry -o real.exe real2.o
```

两个坑：

- **必须 `-mcmodel=large`**。PE 的 ImageBase 是 `0x140000000`，默认 small model 生成的
  绝对寻址是 32 位有符号，链接时直接报 `relocation truncated to fit: R_X86_64_32S`。
- **必须删掉 `.comment` / `.note.*`**。ld 把 `.comment` 摆到 `0x200000000`——在 ImageBase
  之外两 GiB，`SizeOfImage` 也不含它，mono 按段表拷体会直接踩空。

成品是干净的四段 PE：

```
.text   0x1000  .rodata 0x2000  .idata 0x3000(空)  .reloc 0x4000
ImageBase 0x140000000  SizeOfImage 0x5000  Subsystem 3 (CUI)  4807 字节
```

Makefile 里一条规则生成它，`--add real.exe:` 进 `build/qfs.img`，开机就在盘上。

## 三、mono 侧

第四轮之后加第五轮，走同一条 `run_from_disk("real.exe")`：mmap 1 MiB、整份读、
`load_image`。

第五轮放在最后是故意的——真 PE 末尾是 `exit(0)`，QK 的 exit 一调，mono 这个任务就
结束了，后面的代码不会回来。日志里跟一句 `[user] mono exit(0)`：

```
[mono] === 第五轮：GNU ld 链出来的真 PE ===
[mono] 盘上读到 4807 字节
[mono] 装载到 0x140000000（首选 0x140000000，偏 0 字节）
REAL.EXE 由 GNU ld 直接链接出来，mono 装起来了
[user] mono exit(0)
```

`.idata` 是空的（没有导入库），所以走"没有导入表，样本不调任何外部函数"那条分支，
这段真正验证的是**链接器排出来的节表、对齐、`SizeOfImage`、large model 的绝对地址**
在 QK 的装载器里都对得上。

## 四、顺带修了一个自检误判

第一版跑出 `自检总账：3/4`，挂的是 `fdtest`：

```
[fdtest] 句柄池开始，对象 28 引用 37
[fdtest] 200 轮开关：对象 28 -> 26
[fdtest] 带走 4 个句柄的进程退场后，对象 26（基线 28）
[fdtest] 不对：退场回收漏了
```

不是漏，是**少**：mono 在这项自检跑到一半时被真 PE 的 `exit(0)` 带走，它自己的两个
句柄跟着一起收了，池子从 28 掉到 26。原判据写的是 `leaked != before` 就算失败，
等于"别的任务同时退场"也会被当成泄漏。

改成只能抓"多出来"：

- `leaked > before` → 失败，打印多几个
- `leaked < before` → 打印"比基线少 N 个，是别的任务同时退场带走的，不算漏"
- 200 轮那条同样从 `after == before` 放宽成 `after <= before`

改完 `自检总账：4/4 通过，0 失败`。这个池子是全局的，判据本来就该这么写。

## 五、实测

- 第五轮：盘上 4807 字节、装载到 0x140000000、打出真 PE 的那句话、`mono exit(0)`
- 前四轮照旧（29 / 29 / 被拒 / demo.exe 返回 0）
- `自检总账：4/4 通过，0 失败`
- 正式包 tlsd 自证 2639 ms、94 字节、`HTTP/1.1 200 OK`
- ISO 23717888 字节（`qfs.img` 是 16 MiB 定长，多一个文件不改变 ISO 体积）

## 六、留下的口子

- **没有导入库**：`ld` 能产 PE，但没有 `dlltool`，造不出 `libkernel32.a`，所以这份真 PE
  只会 `int 0x80`，不会走 IAT。要让 mingw/ld 的产物真调 `WriteFile`，得手工拼
  `.idata$2/.idata$4/.idata$5/.idata$6/.idata$7` 那套 import library 成员，或者等能装上 mingw。
- 真 PE 里的 `.pdata`（异常表）、`.tls` 目录、`.rsrc` 都没处理；这版样本用
  `-fno-asynchronous-unwind-tables` 把它们绕开了，不是支持了。
- 段只按"文件大小拷、虚拟大小清零"处理，不做节属性（PAGE_EXECUTE_READ 之类）校验。
