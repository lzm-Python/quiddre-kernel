# QK 0.2：多任务浮点现场（fxsave/fxrstor）

## 症状

B.L. 的 `.qe` 程序一碰浮点就 `EXCEPTION 6`（#UD）。开了 `enable_sse()` 之后单线程正常，
但**两个任务同时在算浮点**时数字会串：紧循环里 `s += 1.0` 累加 3,000,000 次，
读出来是 10,060,618。

## 根因

内核的切换只有一条路径（中断帧），只保存通用寄存器；`xmm/y87` 现场谁也没管。
定时器抢占时，A 的 `s` 还在 `xmm0` 里，B 跑起来把 `xmm0` 写成自己的 `s`，
回来 A 接着加就是别人的数。

## 改法（kernel/sched.c）

- `struct task` 加 512 字节 16 字节对齐的 `fxs[]`。
- `task_prime()` 把这一块初始化成默认值：`FCW=0x037F`、`MXCSR=0x1F80`
  （异常全屏蔽、四舍五入到最近），否则第一次 `fxrstor` 装进一堆 0，ring3 碰 NaN/除零就吃异常。
- `sched_switch_from()`：切走前 `fxsave64 cur->fxs`，切进去前 `fxrstor64 nxt->fxs`。
  位置在 CR3 换完之后、`switch_to` 之前，仍在中断上下文，IF 关着，不会被二次抢占打断。

## 自检（tools/sse-selfcheck.c）

两个线程各跑 3,000,000 次 `s += 1.0` / `s += 2.0`（不主动让出，全靠抢占切），
主线程睡等。编译成一个 `sse3.qe` 放进 QFS，`run sse3.qe`：

| 内核 | 结果 |
| --- | --- |
| 打补丁前 | `t1=10060618 (want 3000000) t2=10842072 (want 6000000)` → BAD |
| 打补丁后 | `t1=3000000 t2=6000000` → OK |

另外 `fx.qe`（B.L. 编的，120 次 `睡(6)` 中间夹浮点）在补丁后：0.1×120 累加得
11.9999999999、`1.5*i` 求和得 10710、`根号(2)` 得 1.41421356237，全对。

编译自检程序（clang 不在时用主机 gcc 也行）：

```
gcc -std=gnu11 -ffreestanding -fstack-protector-strong -mstack-protector-guard=global \
    -fno-pic -fno-pie -mno-red-zone -mcmodel=small -O2 -nostdlib \
    -Iboot/usr/c -Iinclude -msse -msse2 -c tools/sse-selfcheck.c -o /tmp/sse3.o
ld -T boot/usr/usr.ld -nostdlib -static -z max-page-size=0x1000 -m elf_x86_64 \
    -o /tmp/sse3.qe build/uc/crt0.o build/uc/libc.o /tmp/sse3.o
```

## 还没做的

- 画布/字库这类不涉及浮点，不受影响。
- `fxsave` 是每任务的，上下文切换变慢一点点（512 字节读写），量测前不做优化。
