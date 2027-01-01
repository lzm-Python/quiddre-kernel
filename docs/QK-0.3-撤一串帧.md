# QK 0.3 撤一串帧（b163）：RtlUnwind 与链式续段

b162 能撤一帧了。这一版把撤帧从"一次"推到"一串"：从当前帧一路往外撤，撤到指定
边界为止，再把寄存器装回去、跳到指定的续点。真 Windows 的 `RtlUnwind` 也是不返回
的——它借着撤干净的栈直接跳进 cleanup。

## 读侧补的三样

**链式续段。** `UNW_FLAG_CHAININFO`（Flags 里的 4）表示这张 `UNWIND_INFO` 的码后面
还挂着一个 `RUNTIME_FUNCTION`，指向同一帧的第二段码。撤这帧要把两段码叠着用：
先执行本段，再顺着链递归。链的位置在 `4 + CountOfCodes*2` 之后，按 4 字节对齐。

**xmm 保存。** `UWOP_SAVE_XMM128`（8）与 `_FAR`（9）：槽里的偏移以 16 字节为单位，
把 16 字节搬回 CONTEXT 的 `Xmm0` 起（`0x1a0 + 寄存器号*16`）。`SAVE_NONVOL_FAR`（5）
同理，只是偏移是两个槽拼出来的 32 位。

**机器帧。** `UWOP_PUSH_MACHFRAME`（10）：栈上是 `Rip, Cs, EFlags, Rsp, Ss`，
带错误码时（信息非 0）前面还多一格。这一条不跟"取返回地址"那套走——机器帧自带
完整的目标 Rip 和 Rsp，撤完直接返回。

## RtlUnwindCtx：跳过去而不是返回来

真 `RtlUnwind` 从 TEB 里拿当前上下文，QK 没有线程库，所以先做 QK 版：把 CONTEXT
显式交进来。

```
RtlUnwindCtx(ctx, target_frame, target_ip)
```

从 `ctx.Rip` 一路查表、撤帧，直到 `sp` 碰到 `target_frame`；然后把 `Rip` 换成
`target_ip`、`Rsp` 换成 `target_frame`，装回寄存器跳过去。撤了几轮写进 CONTEXT 的
`ContextFlags` 格子（`0x30`），给样本核对。

跳板是段汇编（单独放进 `.qkrsm` 段，避免顶层 asm 被塞进 `.text` 开头跟别的函数挤在
一起）：r11 当源指针，通用寄存器逐个装，`xmm6-15` 是非易失的也要装，`xmm0-5` 是易失
的不管；最后换 `rsp`、`jmp` 到 Rip。

## 样本：三层真调用链

`tools/petest/real9.c` 搭的是真调用链，不是摆出来的假帧：

```
launcher        把 rsp 切到自备假栈，涂好魔数，call 层1
  层1  .qkfn3   push rbp / mov / sub 0x10 / push rdi / call 层2
    层2  .qkfn4 push rbp / mov / sub 0x30 / push rsi / call 层3   ← 表拆链头+续段
      层3  .qkfn5 push rbp / mov / push rbx / sub 0x20 / 存 xmm6@0x10(rsp)
         mid 处把现场交给 RtlUnwindCtx，临时把 rbx/rsi/rdi/xmm6 涂成另一组魔数
```

栈切到假栈是关键：真栈有红区、又被编译器复用，摆不住东西（b162 就栽在这上面）。
切过去之后三层用的是真函数、真 `call`、真序言，但栈完全受控。

另一路单独摆一个机器帧给解释器认：错误码 + `Rip/Cs/EFlags/Rsp/Ss`，直接调
`RtlVirtualUnwind`，看五样能不能从栈上取出来。

## 两个坑

**一、`CountOfCodes` 数的是槽，不是码条。** 层3 有 5 条码，但 `SAVE_XMM128` 占两槽，
所以 `CountOfCodes` 是 6。写侧按条数写 5，读侧 `i < ncode` 走到第 5 槽就收工，最后
那条 `push rbp` 从来没执行——撤完 sp 停在 `rbp`，取返回地址取到了存旧 `rbp` 的格子，
`Rip` 变成 `0x140009a20`（假栈里的地址）。追这条花了三轮，因为现象跟"栈布局不对"
一模一样。现在 `mkpdata.py` 的 `code_slots()` 负责折算。

**二、链标志位在 Flags 里，不在字节最低位。** `UNW_FLAG_CHAININFO` 是 Flags 的第 2 位，
也就是 `UNWIND_INFO` 第一字节的 bit5——`u[0] & (1<<2)` 判断的是 Version 的位，永远
不成立。写侧 `4<<3` 是对的，读侧得 `(u[0] >> 3) & 4`。

## 判据

```
机器帧撤完：Rip 0x1122334455667788 Rsp 0x1ff0000 EFlags 0x246 Cs 0x33 Ss 0x2b
            → 机器帧五样都从栈上取出来了（对）

层3 帧内：sp 0x1400099b0 rbp 0x1400099d8
撤：0x14000501d sp 0x1400099b0  → 撤完 Rip 0x14000400e（层2 里）
撤：0x14000400e sp 0x1400099e8  → 链头无码，顺链撤完 Rip 0x14000300e（层1 里）
撤：0x14000300e sp 0x140009a30  → 撤完落到 0x140009a58（launcher 帧底）
撤了几轮 3
非易失寄存器 rbx/rsi/rdi = 0x0a0a0a0a0a0a0a0a ×3
xmm6 回来 0x1234567890abcdef
```

六条结论全"对"：停在 launcher 帧底、撤了三轮、Rip 换成 `target_ip`、三个非易失
寄存器回到 launcher 涂的值、xmm6 从栈上找回来、机器帧五样都对。

自检 4/4 通过。`fdtest` 的退场审计留了 2 个对象的噪声口子：池子是全局的，跑这项的
时候 mono、桌面代理也在开关自己的句柄，一两个抖动不是退场漏（真漏一次就是 4 个，
且方向只会是"多"）。

## 还没做的

- `UNW_FLAG_EHANDLER` 的处理器真被调用（`__C_specific_handler` 那套）
- `RtlUnwind` 的标准四参形态（要从线程上下文拿 CONTEXT，等 TEB）
- `RtlDispatchException`：真异常进来以后按 `.pdata` 找处理器、判断能不能接、接不住
  就继续往外撤
