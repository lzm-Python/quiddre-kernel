# QK 0.3 导入表（b151）：PE 可以调 KERNEL32.dll 了

前两批解决的是"装进地址空间、跳到入口"。可真正的 exe 一进 `main` 就要调
`WriteFile`、`ExitProcess` 这些东西——它们在导入表里，加载器不填，程序第一步
就跳到空指针。这一批把导入表接上。

## 一、样本不再自己走 syscall

上一版样本的机器码直接 `int 0x80`。这一版改成：

```
mov ecx, 1                       ; hFile，伪句柄，QK 忽略
mov rdx, <消息地址>               ; 一条 DIR64 重定位
mov r8d, 77                      ; n
call qword ptr [rip + disp]      ; 走 IAT 里的 WriteFile 槽
ret
```

`call` 用 RIP 相对寻址，所以镜像搬到哪儿都成立，不用为它做重定位。IAT 槽里
初始写的是"名字 RVA"——和真 exe 一样。加载器要是不填，这条 call 就会跳到
`.idata` 自己的数据上，立刻露馅。

`.idata` 里按 PE 的规矩摆了：导入描述符（`KERNEL32.dll` + 全零收尾）、
ILT、IAT、两个 `hint/name` 项（`WriteFile`、`ExitProcess`）。

## 二、加载器怎么填

顺序很关键：**先重定位，后填 IAT**。IAT 里写进去的是桩函数的运行期绝对地址，
这些地址不参与 `.reloc`；反过来先填再重定位，就等于拿没搬过的地址去比较。
真 Windows 加载器也是这个顺序。

填的过程：读数据目录第 1 项 → 逐条走 20 字节的描述符 → 认 DLL 名（只认
`KERNEL32.dll`，不分大小写）→ 走 ILT，取每个 `hint/name` 项（跳过 2 字节 hint）
→ 查名字对桩 → 写进 IAT 同一序号的槽。

拒绝规则说清楚：**名字不认识就整份拒掉**（返回 15），不填 0、不填跳过。
IAT 里留 0 等于让程序跳到 0 页——那种崩法查起来比加载器直接报错难十倍。
序号导入（条目最高位为 1）同样拒，这一版没有按序号导出的表。

## 三、桩函数：ABI 就在这几行里

Windows x64 传参在 `rcx/rdx/r8/r9`，QK 的 syscall 要 `rax=号、rdi/rsi/rdx`。
桩写成裸函数，第一条指令就搬寄存器：

```c
__attribute__((naked)) static long pe_writefile(void) {
    __asm__("mov %rdx, %rsi\n\t"   /* buf */
            "mov %r8, %rdx\n\t"    /* n */
            "mov $1, %edi\n\t"     /* fd 1 */
            "mov $1, %eax\n\t"     /* sys_write */
            "int $0x80\n\t"
            "ret");
}
```

裸函数不生成序言/尾声，也不碰栈，所以不会和 PE 的栈帧打架。
`WriteFile` 忽略 `hFile` 与 `lpNumberOfBytesWritten`（QK 只有标准输出一个去处）；
`ExitProcess` 固定按 0 退（`xor %edi,%edi`）。

## 四、三轮实测

```
第一轮（首选基址 0x140000000 落位，偏差 0）
  导入 KERNEL32.dll：WriteFile、ExitProcess
  IAT 填好 2 项
  导入表通了：WriteFile 从 KERNEL32.dll 解析进来，IAT 直接调用
  入口返回 77

第二轮（map_at 回 -17，装到 0x4000000，偏差 -5301600256）
  重定位 DIR64 1 条，已按偏差修地址
  IAT 填好 2 项（桩地址是绝对地址，与偏差无关）
  同一条消息再打一遍
  入口返回 77

第三轮（把导入名改成 WriteFilX）
  符号不认识：WriteFilX（目前只提供 WriteFile / ExitProcess）
  → 返回 15，程序没跑
```

77 是消息字节数，等于 `WriteFile` 的返回值——说明 PE 确实是**通过 IAT**
调到桩、再由桩进 syscall 写出来的，不是自己 `int 0x80`。

## 五、这一批踩的两个坑

1. **第三轮的变异抓错了字符串。** 样本自己打印的文案里也有 "WriteFile" 这
   三个字，第一版变异拿裸词全局搜，改中的是文案、不是导入名——结果导入照样
   成功，"应当被拒"那一轮反而报了"没被拒"。改成按结构定位：只认"两个字节的
   hint 全 0 + 名字 + 结尾 0"这一串。教训是**改测试夹具要锚结构，不能锚裸词**。
2. **上一批的提交切在了另一条线签名的中间。** b150 把 `proc.c` 里 5 参数的
   `surface_grab` 调用提交了，而 `surface.c` 还是 4 参数那一版——单看 `90e4391`
   编不过，是并发那条线的 `dcff87e` 把它补齐的。以后跨线的签名改动只能整组
   进，或者干脆不进。

## 六、这一批怎么隔离着做

另开了一个 git worktree `/home/user/qk-mono`（分支 `b151`），从 main 拉出来单独
构建、单独提交。主树的 `boot/usr/c/netd.c` 还带着 DNS 那条线的半成品（`dns_in`
用 `g_dns_trace` 在前、定义在后），在那儿根本编不过——隔离之后这批的验证不受
它影响。代价是 worktree 缺 `limine`、`limine-*.bin/sys`、`BOOTX64.EFI`、`limine.h`
这些不入库的引导文件，得从主树拷。

## 七、改动清单

- `boot/usr/c/mono.c`：导入表解析 + 两个裸桩 + 第三轮拒绝自证
- `boot/usr/c/mono_sample.c`：`mkpe.py` 重新生成（2048 字节，带 `.idata`）
- `tools/mkpe.py`：加 `.idata` 段与导入目录，代码改成 `call [IAT]`
- `docs/QK-0.3-导入表.md`（本文）
- `qk-desktop.iso`：23693312 字节

## 八、下一步

内核导出表（`QK32.dll` 那一侧）：把 syscall 以"名字 → 号"的方式公开出去，让
加载器不用在 `mono.c` 里硬编 `WriteFile`/`ExitProcess`；再往后是 `HeapAlloc`
（要 78 号 `uva_stats` 之外的真实堆）、`CreateFile`/`ReadFile`（接 QFS）。
真 exe 要跑起来，缺的是这一串 API，不是加载器。
