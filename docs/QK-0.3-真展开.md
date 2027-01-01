# QK 0.3 真展开（b162）：RtlVirtualUnwind 按展开码把一帧撤回去

b161 认了 `.pdata`，能查表了，但查出来的 `UNWIND_INFO` 只是数了数、没执行。
这一版把展开码逐条解释并执行，`RtlVirtualUnwind` 从"查表壳子"变成能真撤一帧。

## 写侧：mkpdata.py 改成多函数

一个 `RUNTIME_FUNCTION` 一条，按段名约定收集：

| 段名 | 函数 | 展开码 |
|---|---|---|
| `.qkfn` | `qk_probe` | 无（叶函数），带 `UNW_FLAG_EHANDLER` |
| `.qkfn2` | `qk_framed` | 6 条，帧指针 rbp |

段名比较必须先削尾点再精确比：`startswith(".qkfn")` 会把 `.qkfn2` 当成
`.qkfn`，两个函数串到一条表项上。

`.pdata` 按 `Begin` 升序写，`UNWIND_INFO` 依次贴后，4 字节对齐。挂载位置按
"装得下就放"挑：`.rodata` → `.reloc` → `.idata`。样本一长，`.rodata` 常被
字符串挤满（这次只剩 19 字节），就得往下找别的段。

## 样本：手写序言与展开码一一对应

`tools/petest/real8.c` 的 `qk_framed` 是 `__attribute__((naked, section(".qkfn2")))`
的手写汇编，序言十字节：

```
push rbp
mov  rsp, rbp
sub  rsp, 0x40
push rbx
push rsi
push rdi
```

对应六条展开码（`mkpdata.py` 里的 `QK_FRAMED_CODES`，位置 = 指令末尾距函数起点的偏移）：

| 码 | 位置 | 动作 | 信息 | 含义 |
|---|---|---|---|---|
| 0 | 10 | 0 | 7 | `push rdi` |
| 1 | 9 | 0 | 6 | `push rsi` |
| 2 | 8 | 0 | 3 | `push rbx` |
| 3 | 7 | 2 | 7 | `sub rsp, 0x40`（`UWOP_ALLOC_SMALL`，值 = 信息×8+8） |
| 4 | 3 | 3 | 0 | `SET_FPREG`（帧寄存器 = rbp，帧偏移 0） |
| 5 | 1 | 0 | 5 | `push rbp` |

编译侧必须给 `-fcf-protection=none`：否则 gcc 插 `endbr64`，把所有 `CodeOffset`
往后推 4 字节，展开码就全对不上了。

## 读侧：qk32_vunwind

按 `CodeOffset` 降序遍历，`off < code_off` 的条目跳过（那条还没执行）。实现四类：

- `UWOP_PUSH_NONVOL`：`sp -= 8`，把 `[sp]` 取回该寄存器
- `UWOP_ALLOC_SMALL`：`sp += 信息×8 + 8`
- `UWOP_ALLOC_LARGE`：区分 `信息==0`（下一槽 ×8）与 `信息==1`（下一对槽 ×32 位）
- `UWOP_SET_FPREG`：`sp = ctx[帧寄存器] - 帧偏移×16`
- `UWOP_SAVE_NONVOL`：按槽里的偏移从栈上取值
- XMM 类只按槽位跳过，不改 xmm 寄存器

收尾：`ret = [sp]`；`ctx.Rip = ret`；`ctx.Rsp = sp + 8`；`*establisher_frame = sp + 8`。

CONTEXT 的寄存器布局按 Win64：`rax,rcx,rdx,rbx,rsp,rbp,rsi,rdi,r8..r15` 从 `0x78`
起每 8 字节一格，`Rip` 在 `0xf8`。

## 三个坑

**一、naked 蹦床搬不动 8 个参数。** 微软 x64 前 4 个参数在 rcx/rdx/r8/r9，后 4 个
在 `[rsp+0x28..0x40]`。手写蹦床转 SysV 时把栈参数搬错了，`ctx` 拿到的是 pc、
`begin/end` 读成 0、`CodeOffset` 变成 8203，最后崩在 `mov (%r15),%rax`。

改成直接给 C 函数挂 `__attribute__((ms_abi))`、删掉蹦床、表项直接指向
`&qk32_vunwind`，参数立刻全对（`ctx 0x140005000`、`begin 0x2000`、`off 11`）。

**二、真实栈上摆的帧会被踩。** 起初在真调用里取 `snap`，从"帧内 rsp + 0x60"读
返回地址，读到 0。展开路径本身没问题（sp 一路 0x1ffaae8 → `SET_FPREG` 后 0x1ffab40
→ push rbp 后 0x1ffab48），但样本自己在同址另一次读能读到 `0x140001371`。

根因是 SysV 的红区：`call qk_framed` 的返回地址槽正好落在调用者的红区最低 8 字节，
编译器在调用返回后继续复用那块。**这不是 mono 的 bug，是采样方式不对。**

改成自备假栈：一块 512 字节的 `.bss`，按序言摆好返回地址魔数 `0xaabbccdd`、
旧 rbp、三个寄存器值，`CONTEXT` 直接指向它。展开结果完全受控、可逐项核对。

**三、逐字符写会丢、会交错。** 判据打印原来走 `pc()` 逐字符 `write`，被别的进程
的日志插进来、还丢了一百多字节，四条结论只剩半条。改成攒进一块缓冲、一次
`int $0x80`（rax=1）整块写出去。

## 判据

```
假栈 R 0x00000001400055a0
展开后 Rip  0x00000000aabbccdd
展开后 Rsp  0x00000001400055a8  EstablisherFrame 0x00000001400055a8
寄存器 rbx 0x2222222222222222 rsi 0x3333333333333333 rdi 0x4444444444444444
Rip 取到栈上的返回地址（对）
Rsp 退到调用者栈顶（对）
三个非易失寄存器按展开码从栈上找回（对）
EstablisherFrame 也对（对）
```

自检总账 4/4 通过，0 失败。正式包开机自证：`example.com 取回 94 字节，1487 ms，
首行「HTTP/1.1 200 OK」`。ISO 23738368 字节。

## 还没做的

- `UNW_FLAG_CHAININFO`（链式续段）没跟
- `UWOP_SAVE_XMM128` 只跳槽位，不真恢复 xmm
- `UWOP_PUSH_MACHFRAME` 不处理
- `__try/__except` 的真正异常分发（`RtlDispatchException` / `RtlUnwind`）没有
