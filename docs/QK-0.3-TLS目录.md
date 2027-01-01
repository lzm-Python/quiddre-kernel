# QK 0.3 · TLS 目录（b160）

PE 的数据目录第 9 项是 `.tls`。它以前一直被 mono 忽略，因为我们的样本都是
手写汇编、不用线程本地存储。但真 Windows 程序离不开它——MSVC 的 `__declspec(thread)`
自不必说，连 CRT 的 `errno` 在某些运行库里都是 TLS 变量。这一步补上。

## 一、`.tls` 目录长什么样

40 个字节，五个字段：

    +0   StartAddressOfRawData   VA   TLS 模板的起点（文件里那份初始值）
    +8   EndAddressOfRawData     VA   模板终点
    +16  AddressOfIndex          VA   一个 4 字节槽，加载器往里写"这是第几个 TLV 槽"
    +24  AddressOfCallBacks      VA   TLS 回调数组（以 NULL 结尾），我们没有
    +32  SizeOfZeroFill          u32  模板之后要补多少个零字节
    +36  Characteristics         u32  对齐（低四位）

加载器要做四件事：给每个线程分配一块"模板 + 零填"大小的内存；把 `AddressOfIndex`
指向的槽写成 TLV 索引；如果 `AddressOfCallBacks` 非空，在新线程里依次调用；把
指针记进进程/线程的 TLS 数组。

QK 现在只有单线程，所以第四件事先不做——`g_tlv[]` 就是那张表。

## 二、gcc 在 Linux 上产不出 PE 的 TLS 模型

`-fno-pic -mcmodel=large` 这套参数产的是 ELF，`__thread` 编出来是 ELF 的
`PT_TLS` 加 `%fs` 段寄存器方案。`ld -m i386pep` 只负责把 ELF 目标文件拼成 PE，
它不会凭空给一个 `PT_TLS` 翻译出 `.tls` 目录（更何况我们没有 `PT_TLS`）。

所以只能**链接之后手工挂**。`tools/mktls.py` 干这件事：

1. 读 PE 头的段表，找第二个 `.rodata` 段（第一个是 `.rdata` 字符串常量，长度常年不整）。
2. 在那个段的 `vsize` 之后的空档里塞：40 字节目录 + 16 字节模板。
   raw 对齐到 512，`vsize + 56 <= rawsize` 就能塞下。模板内容是 `QKTLS\0\0\0` 加零。
3. 找 `.bss` 段尾部空档，划 8 字节当 `AddressOfIndex` 槽（4 字节足够，留余量）。
4. 改可选头 `opt + 112 + 9*8` 那一项：RVA/Size 填上新目录。
5. 同步把两个段的 `vsize` 加起来——不改的话加载器映射不到那块内存。

实跑输出：

    TLS 目录挂在 RVA 0x3023，raw 0x304b，索引槽 0x42dc（7291 字节）

`0x3023` 是第二个 `.rodata` 的 RVA `0x3000` 加它原来的 `vsize 0x23`；索引槽在
`.bss` 的 RVA `0x4000` 加 `vsize 0x2dc`。

## 三、mono 侧怎么认这块

`load_image` 里导入表之后、跳入口之前：

    unsigned tls_rva = rd32(opt + 112 + 9 * 8);
    unsigned tls_sz  = rd32(opt + 112 + 9 * 8 + 4);
    if (tls_rva && tls_sz >= 40) {
        /* 读 Start/End/Index/Callbacks/ZeroFill，算 nraw，mmap(pages, 7) 分配块，
           拷 raw，找第一个空的 TLV 槽，把块地址写进 g_tlv[slot]，
           把 slot 号写回 AddressOfIndex 指的那个 VA。 */
    }

块用 `sys_mmap(pages, 7)`——可读写执行。`prot` 写死 7 是因为我们目前所有
mmap 都这么给；TLS 块其实只要 3，这一格以后可以收紧。

块地址与页数记到 `g_tls_blk` / `g_tls_pages`，`bail()` 里跟镜像一起 `sys_munmap`
还掉（b155 那次"5 页没还、下一轮 map_at 回 -17"的教训）。

槽位分配复用 b159 的 `g_tlv[8]` / `g_tlv_used[8]`：目录占一个槽，用户的
`TlsAlloc` 从那之后开始拿。日志里能看到 `TLS 目录：… 索引 0` 和第七轮
`real5` 的 `TlsAlloc -> 槽 1`——不撞。

## 四、撞出来的真 bug：PE 头不是"段"，之前根本没映射进镜像

这一批最值钱的收获不是 TLS，而是这条。

`real6.exe` 的自检方式是"按 PE 头自己找 `.tls` 目录"：读 `base + 0x3C` 拿
`e_lfanew`，跳到可选头，读第 9 项数据目录。它用的是 `GetModuleHandleA(0)`
拿到的 `g_img`，也就是内存里的镜像。

结果它打「PE 头里没有 TLS 目录」，而 mono 那边明明解析成功、块都分配好了。

原因是 mono 装载时**只拷段体**：

    [mono] 段体拷完 3584 字节，其余按零

PE 头（`SizeOfHeaders` 那块，我们样本里 0x400）不属于任何段，从来没被拷进镜像。
于是程序读自己的 `e_lfanew` 读到 0，读数据目录读到全零。mono 自己是从文件读头，
所以一切正常——两边的"头"不是同一个东西。

真加载器（Windows 的 `LdrpMapImage`）会把 headers 一起映射，`SizeOfHeaders` 就是
为此存在的。补上：

    unsigned hdr = size_hdr;              /* opt + 60 */
    if (hdr > len) hdr = len;
    if (hdr > size_image) hdr = size_image;
    for (i = 0; i < hdr; i++) actual[i] = f[i];

段从 0x1000 起，头 0x400，不重叠。日志改打「段体拷完 N 字节（含 PE 头 1024）」。

补上之后 `real6` 立刻自己认出了目录。这条修复对以后所有"程序要读自己 PE 头"的
场景（自解压、反射式装载、调试器、`GetModuleHandle` 后反向找资源）都是必需的地基。

## 五、判据

第八轮 `real6.exe`（7291 字节，TLS 目录链接后挂）：

    [mono] TLS 目录：raw 16 字节 + 零填 8，块 0x4100000，索引 0
    REAL6.EXE 找自己的 TLS 目录
      目录 RVA 0x3023：raw 16 字节，零填 8，回调 0x0
      AddressOfIndex 里写着 0（mono 填的槽号）
      TlsGetValue(0) = 0x4100000
      镜像 raw 首 8 字节 0x534c544b51，块首 8 字节 0x534c544b51 一致
      零填区 8 字节，非零 0 个
    REAL6.EXE 收工
    [mono] 第八轮返回 0

`0x534c544b51` 就是小端的 `QKTLS`。三处对上：目录读得到、块首内容等于镜像里的
模板、零填区确实是零。

自检总账 `4/4`，正式包 `[tlsd] 开机自证（第 1 次）：example.com 取回 94 字节，
1502 ms，首行「HTTP/1.1 200 OK」`。ISO 23734272 字节。

## 六、还差的

- `AddressOfCallBacks` 只读不用，回调没调。单线程下暂时无害。
- TLS 块只给进程主线程，`TlsAlloc` 的槽里存的是用户自己 `TlsSetValue` 的值，
  跟 `.tls` 目录那块是两套东西——真 Windows 里两者都归 TLS 数组管，以后要合。
- `.pdata` 异常表仍只当普通段拷入，没有 SEH。
- `.rsrc` 没解析，`FindResource` 一类的符号还没有。
- 段属性（`PAGE_EXECUTE_READ` 等）没校验，一律可读写执行。
