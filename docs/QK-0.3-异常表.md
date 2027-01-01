# QK 0.3 · 异常表（b161）

PE 的数据目录第 3 项是异常表（`.pdata`）。以前 mono 只把它当普通段拷进镜像、
连表头都不看一眼。这一版认表了：能列出多少条、核范围、点一遍 `UNWIND_INFO`
的头，并且让 `RtlLookupFunctionEntry` 有真东西可查。

**先说明边界**：这一版只做"认表 + 查表"，不做展开。`RtlVirtualUnwind` 那套
（按展开码恢复每个寄存器、走链式恢复）还没写，`__try/__except` 也跑不了。

## 一、两张表长什么样

`.pdata` 是 `RUNTIME_FUNCTION` 的数组，每项 12 字节，三个 RVA：

    +0  BeginAddress     函数第一条指令
    +4  EndAddress       函数末尾（不含）
    +8  UnwindInfoAddress 指向 .xdata 里的 UNWIND_INFO

表按 BeginAddress 升序，所以真加载器可以二分。我们样本只有一条，线性扫。

`.xdata` 里的 `UNWIND_INFO` 头四个字节：

    byte0: Version:3 | Flags:5       Version 目前是 1；Flags 见下
    byte1: SizeOfProlog              序言长度（按展开码回退时用）
    byte2: CountOfCodes              UNWIND_CODE 条数
    byte3: FrameRegister:4 | FrameOffset:4

Flags 三位：

    0x1  UNW_FLAG_EHANDLER   这一帧有 __except 处理器
    0x2  UNW_FLAG_UHANDLER   这一帧有 __finally
    0x4  UNW_FLAG_CHAININFO  这一段是上一段的续，UnwindInfo 后面跟着 RUNTIME_FUNCTION

后面紧跟 `CountOfCodes` 条 `UNWIND_CODE`（每 2 字节）；如果带 EHANDLER/UHANDLER，
再跟一个 4 字节的异常处理器 RVA。

## 二、gcc 在 Linux 上产不出 .pdata

`gcc -c` 产的是 `.eh_frame`（DWARF 的调用帧信息），`ld -m i386pep` 只负责拼 PE，
不会把 `.eh_frame` 翻译成 Windows 的 `.pdata`/`UNWIND_INFO`。试过保留 `.eh_frame`
直接链（以前 b156 是把它删掉才链得通），结果链出来还是只有 `.text/.rodata/.bss/
.idata/.reloc`，`dir3` 还是空。

所以跟 `.tls` 一样：链完手工挂。`tools/mkpdata.py`：

1. 从 COFF 符号表取 `qk_handler` 的 RVA；
2. `qk_probe` 的起止直接取 `.qkfn` 段的起止（见下）；
3. 在最后一个 `.rodata` 段的 `vsize` 之后 4 字节对齐处写 12 字节
   `RUNTIME_FUNCTION` 和 8 字节 `UNWIND_INFO`（`0x09 0 0 0` + handler RVA，
   即 Version=1、Flags=EHANDLER）；
4. 改 `dir3`，把该段的 `vsize` 撑到覆盖新内容。

输出：

    异常表挂在 RVA 0x4050：1 条，函数 0x2000..0x2010，展开信息 0x405c，处理器 0x11fc

### 为什么 qk_probe 要独占一个段

一开始想用"函数后面放个 `asm` 标签当末尾"：

    __attribute__((noinline, used, noclone)) int qk_probe(int x) { ... }
    __asm__(".globl qk_probe_end\nqk_probe_end:\n");

结果 `objdump -t` 一看，`qk_probe` 在 `0x1fc`、`qk_probe_end` 在 **`0x0`**——
gcc 把顶层 `asm` 排到了 `.text` 的最前面。这条"符号标记函数末尾"的路走不通。

改成给函数单独一个段：

    __attribute__((section(".qkfn"), noinline, used, noclone)) int qk_probe(int x) { ... }

ld 见到新 section 会自己造段表项、自动算 `SizeOfImage`，不用手工动段表。
段的起止就是函数的起止，没有歧义——`0x2000..0x2010`，正好 16 字节。

## 三、mono 侧

装载里导入表之后、跳入口之前加了"五点六"：读 `opt + 112 + 3*8`，逐条核
`End > Begin` 且 `End <= SizeOfImage`，再点 `UNWIND_INFO`，`Version == 1` 且
`Flags & 1` 的算"有处理器"。日志：

    [mono] 异常表：1 条，可用 1 条，有处理器 1 条

桩 `RtlLookupFunctionEntry(ControlPc, ImageBase, HistoryTable)` 是真实现：
`pc - g_img` 得 RVA，在表里找到 `Begin <= rva < End` 的那条，把条目地址交出去，
`*ImageBase = g_img`。找不到返回 0——真 Windows 行为（叶子函数没有表项）。

只有一个模块，所以不用遍历模块链表，也不用 `UNWIND_HISTORY_TABLE` 缓存。

## 四、两个坑

**① COFF 符号表指针在 `lf + 12`，不是 `lf + 8`。** 文件头是从 `e_lfanew + 4`
起算的 COFF 头：Machine(2)/NumberOfSections(2)/TimeDateStamp(4)/
PointerToSymbolTable(4)/NumberOfSymbols(4)。按 `lf + 8` 取到的是
`TimeDateStamp`，拿它当偏移去读符号，Python 直接报

    struct.error: unpack_from requires a buffer of at least 1798794791 bytes

**② 注释吞掉了半行代码。** `UNWIND_INFO` 那一行本来是

    unwind = bytes([0x09,0,0,0]) + struct.pack("<I", frva["qk_handler"])

改 Flags 时把前半句替换成了带行尾注释的版本，注释把 `+ struct.pack(...)` 一起
吃了。于是 `unwind` 只有 4 字节：handler RVA 没写、写进去时长度短 4，bytearray
切片赋值**自动把文件缩短 4 字节**，`.idata` 整体前移 4 字节，导入描述符错位成

    Hint=0 / Time=0 / Forward=0x60d8 / Name=0x6050 / Thunk=0

mono 读到 DLL 名字是空串，打「导入 —— 这一版只认 KERNEL32.dll」然后 `bail(14)`。
这种"少 4 字节"的错位很难从日志里看出来，是靠对比 `objdump -p` 的导入表才抓到。

## 五、判据

第九轮 `real7.exe`（7872 字节）：

    [mono] 异常表：1 条，可用 1 条，有处理器 1 条
    REAL7.EXE 找自己的展开信息
      qk_probe(5) = 22
      qk_probe 在 0x140002000，查表拿到 0x140004050
      ImageBase 0x140000000
      RUNTIME_FUNCTION：Begin 0x2000 End 0x2010 Unwind 0x405c
      UNWIND_INFO 版本 1，标志 1，有处理器 1，展开码 0 条，序言 0 字节
      版本对上
      处理器 RVA 0x11fc
      范围 0x10 字节（qk_probe 本体）
      表外地址 0x1400011fc 查表回 0x0（对，没有）
    REAL7.EXE 收工
    [mono] 第九轮返回 0

自检总账 4/4；正式包 `[tlsd] 开机自证（第 1 次）：example.com 取回 94 字节，
2496 ms，首行「HTTP/1.1 200 Ok」`（比 b160 的 1502 ms 慢，多装一轮样本抢串口，
不算退化）。ISO 23734272 字节。

## 六、还差的

- 不展开：`RtlVirtualUnwind` 没写，`UNWIND_CODE` 一条都没解释，`__try` 落不下来。
- `UNW_FLAG_CHAININFO`（链式续段）没处理。
- `.rsrc` 没解析，`FindResource` 一类符号还没有。
- 段属性没有校验，一律可读写执行；`.bss` 之外的段也照拷 raw 不管 vsize。
