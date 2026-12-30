# QK 0.3 MONO 第二块（b149）：PE 装进地址空间，跳到入口真的跑起来

第一块（b148）只读懂了头。这一版把"读懂"变成"跑起来"：映射 → 拷段体 → 按 `.reloc`
修地址 → 调用入口。样本是一段真机器码，走 QK 的 `int 0x80` 写串口，然后 `ret` 回来。

## 一、加载器做了什么

`boot/usr/c/mono.c` 里原来的解析段保留，后面接三步：

**装。** `sys_mmap(size_image, 7)` 拿一块 RWX，得到实际地址 `actual`，`delta = actual - image_base`。
每个段按 `VirtualAddress` 拷 `SizeOfRawData` 字节进去；`VirtualSize` 超出文件体的部分是零
（mmap 出来的页本来就是零页，不用再清）。

**修。** 走数据目录第 5 项（BaseRelocationTable），按块读 `{page, SizeOfBlock}`，每项
`type = ent >> 12`、`rva = page + (ent & 0xFFF)`。`type 0`（ABSOLUTE）跳过，`type 10`（DIR64）
把该处 8 字节加上 `delta`；其它类型直接报错退出，不装作能处理。

**跑。** 入口地址 `actual + AddressOfEntryPoint`，当函数指针调用。返回后 munmap 整个镜像。

## 二、样本换成了真能执行的

`tools/mkpe.py` 生成，不再手搓字节：

```
mov eax, 1          ; write
mov edi, 1          ; fd 1
mov rsi, imm64      ; ← 这一条带 DIR64 重定位，imm64 = image_base + 0x1040
mov edx, 76         ; 串长
int 0x80
ret                 ; 返回值就是 write 的字节数
```

`.text` 在 RVA 0x1000，字符串在 0x1040；`.reloc` 在 RVA 0x2000，一条 DIR64 指向 RVA 0x100C。
`image_base` 挑 `0x4000000`——正好是 QK 匿名映射区的起点，多数情况下 mmap 拿到的就是首选地址。

## 三、踩坑：偏差为零会把重定位的错盖住

第一版 `mkpe.py` 把 DIR64 的 offset 算成 `imm_at`（mov 的起点），实际应该是 `imm_at + 2`
——`48 BE` 是两个字节的前缀，imm64 从第三个字节开始。差了 2 字节。

这个错在第一次跑的时候**完全看不出来**：因为 `delta == 0`，加载器走的是
"偏差为零不用改"分支，一条重定位都不写，样本照样打印。要是只测这一种情况，
这个 bug 会一直躺着，等到哪天真的基址被占走才炸。

所以第二次跑改成两轮对照：

- 第一轮不占位，`delta = 0`，验证"首选地址拿得到"这条；
- 第二轮先 `mmap(size_image)` 占住起点，等镜像拿到**别的**地址后，把占位块 `munmap` 掉，
  再跳入口。

**为什么要还掉占位块**：如果占位块留着，旧首选地址（`0x4001040`）里还有数据，
重定位哪怕没做，`mov rsi` 指过去也能读到"看起来正常"的东西，等于自证失败。
还掉之后那块是空地，重定位一旦失效，`mov rsi` 就指到空地，`write` 会因为坏指针被挡下、返回负数，而不是 76。

## 四、实测

自检版（`SELFTEST=1`）一次开机两轮：

```
[mono] 装载到 0x4000000（首选 0x4000000，偏 0 字节）
[mono] 段体拷完 1024 字节，其余按零
[mono] 重定位 DIR64 1 条，偏差为零不用改
[mono] 跳到入口 0x4001000
PE 跑起来了：入口代码从镜像里直接执行，重定位已生效
[mono] 入口返回 76，镜像 12288 字节这就还掉

[mono] 占位块已还掉，旧首选地址现在是空地
[mono] 装载到 0x4003000（首选 0x4000000，偏 12288 字节）
[mono] 重定位 DIR64 1 条，已按偏差修地址
[mono] 跳到入口 0x4004000
PE 跑起来了：入口代码从镜像里直接执行，重定位已生效
[mono] 入口返回 76，镜像 12288 字节这就还掉
```

两轮 `write` 都返回 76（正好是串长）。第二轮 `delta = 12288`、旧首选地址是空地、
样本仍然正确打印——这三条同时成立，只能说明 imm64 确实被修成了 `0x4003040`。

dsk 自检总账仍 4/4（mtest / cowtest / fdtest / extest），mono 的退出码 0 没影响别人。
正式包（不带 SELFTEST）照旧只有网络自证与 tlsd，`mono.qe` 留在 QFS 里等手动 `run`。

## 五、改动清单

- `tools/mkpe.py`：新增，生成 PE32+ 样本（真机器码 + 一条 DIR64）
- `boot/usr/c/mono_sample.c`：由脚本重新生成（1536 字节，2 段）
- `boot/usr/c/mono.c`：加装载、重定位、跳入口；两轮对照自证
- `qk-desktop.iso`：23674880 字节

## 六、下一步

导入表。下一个样本带 `KERNEL32.dll` 的 `WriteFile` 与 `ExitProcess`，加载器要能把
导入表（`Import Directory`，数据目录第 1 项）读出来、把 `IAT` 里每一项填成 QK 的桩函数地址，
让"Windows 程序"第一次有自己的入口。在那之前还得把 `image_base` 从 `0x4000000`
这条窄巷子里搬出去——真 exe 的首选基址是 `0x140000000`，QK 的匿名映射区只有
`0x4000000..0x8000000` 共 64 MiB，装不下。
