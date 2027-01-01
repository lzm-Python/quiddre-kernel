# Quiddre Kernel (QK)

Quiddre 自研微内核。从零写的 x86_64 内核，不复用 Linux 代码，只借鉴其分层思路。

当前版本：**QK 0.2 "Basis"** — 自建四级页表、自建 TSS/IST、抢占式多任务、ring3 命令行（b21）与可选图形壳，
外加 **QFS 文件系统 + ELF64 加载器**：能跑磁盘上的 ELF，不再只跑写死的机器码。

## 0.2 已具备

- Limine 引导（BIOS + UEFI 双栈），直接进入 64 位长模式
- 自建 GDT / IDT，异常向量 0-31 全部接管，CPU 异常落到 panic 并打印完整寄存器
- 8259A PIC 重映射，PIT 1000 Hz 时基，PS/2 键盘中断
- 串口 COM1 输出（115200 8N1）与帧缓冲文字终端（8x16 位图字体，深色主题）
- 物理页位图分配器，按 Limine 内存映射初始化，自动保留低 1 MiB 与内核自身
- 自建四级页表：HHDM 用 1 GiB 巨页，内核映像 4 KiB 页，切换 CR3 后恒等映射消失（5 页表项，20 KiB）
- 自有内核栈（32 KiB），入口即切换，不再跑在引导器留下的栈上
- TSS 与 IST：双重错误走 IST1（16 KiB）、NMI 走 IST2（8 KiB），崩溃不再三重故障复位
- **ring3 与系统调用**：用户代码页 0x400000、栈页 0x7ff000，PTE 全链带 U 位；IDT 0x80 为 DPL3 中断门；`write` / `exit` 两个调用；进出各用独立栈（TSS.rsp0 临时切到 16 KiB syscall 栈）
- 用户态异常隔离：CPL3 触发 #GP / #PF 只杀用户程序并回 shell，不 panic、不重启
- **抢占式调度**：12 个任务槽、每任务 16 KiB 内核栈、12 ms 时间片，定时器 IRQ / `int 0x81` 自愿让出 / 系统调用返回全走同一条中断帧切换路径
- **内核自带桌面**：1280x800x32 帧缓冲、三个可拖动窗口（System / Console / Tasks）、底栏任务条、PS/2 鼠标（IRQ12）、8x16 字体、脏矩形重绘（拖窗口不整屏刷）
- 控制台窗口：`help` / `info` / `tasks` / `clear` / `spin` / `user` / `halt`，可直接现场起 ring3 任务或 CPU 忙循环任务，验证抢占
- 内置极简 shell（无帧缓冲时的退路）：`help` / `info` / `vmm` / `probe` / `ist` / `disk` / `ls` / `cat` / `run` / `user` / `userbad` / `clear` / `halt` / `fault`
- **ATA PIO 块设备**（第四批）：primary master、LBA28、只读，IDENTIFY 取型号与容量
- **QFS 文件系统**（第四批）：512 B 扇区、128 项文件表、单层根目录；后端支持 ATA 真盘与 limine 内存模块，ISO 因此自带文件系统
- **ELF64 加载器**（第四批）：读 QFS 里的可执行文件，按 PT_LOAD 逐页分配填数据，带 U 位映射，用户栈在 0x2000000 下方，交给调度器当 ring3 任务
- 控制台新命令：`disk`（盘与文件系统状态）/ `ls`（根目录）/ `cat FILE` / `run FILE`（加载并执行 ELF）

## 0.2 第五批（内核补完）

- **内核堆** `heap.c`：`VMM_HEAP_BASE=0xffff900000000000`，按需映射页、首次适配、相邻合并，上限 32 MiB
- **每任务独立地址空间**：`vmm_new_space()` 复制内核三类条目、`vmm_map_user_at` / `vmm_user_phys_at`、
  `task.cr3` 与切任务时 `write_cr3`；ELF 加载器改为在自己的 PML4 里映射，用户程序之间不再互相踩
- **用户态按需分页**：栈 64 KiB 窗口与用户堆 `0x3000000..0x3040000` 缺页即补页，别的照样杀进程
- **文件系统写路径**：`ata_write` / `ata_flush`、`qfs_write_file` / `qfs_delete` / `qfs_sync` / `qfs_mkfs`；
  没有空闲位图，靠文件表扫空隙分配；`close` 时一次性刷盘
- **用户态最小 libc** `boot/usr/c/`：crt0 + printf/malloc/字符串 + `open/read/write/close/unlink` 系统调用，
  C 写的 `fsw.qe` 能建文件、读回、删文件
- 新系统调用：0 read / 3 open / 4 close / 5 unlink（1 write 扩成 fd≥3 走文件）
- 控制台新命令：`write FILE TEXT`、`mkfs`
- 验证：`tools/smoke06.py` 同一块盘开两次机，`t1.txt` 682 B 跨重启仍在、内容一致

## 0.2 第六批（IPC 与用户态输入）

- **键盘归用户**：`keyboard_set_owner()`，用户任务 `read(0, …)` 时接管输入，退出时归还
- **系统调用里阻塞**：`block_retry()` 把 `rip` 退回 `int 0x80` 再让出 CPU，唤醒后用户态自动重试
- **管道** `pipe.c`：8 条 × 4 KiB 环缓冲，读写引用计数，写端全关时读端拿到 EOF
- **共享内存** `shm.c`：按 key 命名，同一批物理页在多个地址空间挂到 `0x4000000`
- **spawn**：`spawn(path)` 直接复用 ELF 加载器给新程序开地址空间
- 新系统调用：6 pipe / 7 shm / 8 spawn；`read(0)` 从键盘取字节并阻塞
- 用户程序：`ipc.qe` + `ipc-child.qe`（管道 + shm + spawn 三条路一起验）、`kbtest.qe`（键盘阻塞读）

## 0.2 第七批（阻塞态与句柄）

- **真正的阻塞**：`T_BLOCKED` + `chan` 通道，`sched_block_from()` 摘出可运行集合，
  `sched_wake()` 键鼠/管道/关闭事件唤醒；`tasks` 里能看到 `block`
- **每任务 fd 表**：`g_fd[MAX_TASKS][MAX_FD]`，fd 号不再是跨进程句柄，退出时 `kfile_close_all`
  回收引用与缓冲
- **句柄传递**：`sendfd(9)` / `recvfd(10)` 走管道中转槽，转移所有权不减引用计数；
  `spawn(path, inherit_fd)` 把父进程一个句柄复制到子进程 fd 3 作为起点
- 用户程序：`ipc.qe` 改成"继承 + 传递"模型（父进程递完再写旧 fd 得 -1）、`block.qe` 阻塞态演示

## 构建

依赖：clang、ld.lld、nasm、xorriso、qemu-system-x86_64（Debian/Ubuntu 一条命令装齐）

```
sudo apt-get install -y clang lld nasm xorriso qemu-system-x86 mtools dosfstools
make          # 生成 qk.elf
sh tools/fetch-limine.sh   # 首次拉取 Limine 引导器与头文件
make iso      # 生成 qk.iso（BIOS+UEFI 可引导）
make run      # QEMU 无界面启动，串口直接打到终端
make qfs      # 用 tools/mkfs_qfs.py 打包 build/qfs.img（含 hello.qe / spin.qe / readme.txt）
make run-disk # -M pc + 挂 qfs.img 当 primary master，验 ata 读路径
python3 tools/smoke03.py user  # 自动验：ring3 → int 0x80 write/exit → 回内核，再验 CPL3 越权被拦
python3 tools/smoke04.py all   # 自动验：桌面 → 控制台命令 → 起 ring3 任务 → 鼠标 → 抢占
python3 tools/smoke05.py all   # 自动验：ata + qfs → ls / cat / run hello.qe → run spin.qe 抢占
python3 tools/smoke02.py vmm   # 自动验：页表接管 + 恒等映射消失
python3 tools/smoke02.py ist   # 自动验：双重错误被 IST 接住
make run-gui  # QEMU 带窗口启动，可看帧缓冲
```

冒烟测试（自动启动、截屏、模拟按键、抓串口日志）：

```
python3 tools/smoke.py
```

产物在 `build/`：`shot-boot.ppm`、`shot-info.ppm`、`shot-fault.ppm`、`serial.log`。

## 目录

```
boot/limine/     引导器二进制与安装工具源码
boot/limine.conf 引导菜单（单入口，超时 0 秒）
kernel/main.c    入口、启动顺序、内置 shell
kernel/gdt.c     全局描述符表与 TSS/IST
kernel/idt.c     IDT、PIC 重映射、IRQ 分发、双重错误兜底
kernel/isr.asm   中断桩（含错误码变体）、描述符加载、自有内核栈、入口切换
kernel/proc.c    ring3 用户程序、系统调用分发、任务收尾、用户任务投放
kernel/sched.c   抢占式调度器（中断帧切换 / 睡眠 / 退出）
kernel/gfx.c     绘图基元（带裁剪区）
kernel/gui.c     桌面、窗口、任务栏、控制台
kernel/mouse.c   PS/2 鼠标
kernel/ata.c     ATA PIO 块设备（只读）
kernel/qfs.c     QFS 文件系统（ata / limine 模块两个后端）
kernel/elf.c     ELF64 加载器
boot/usr/        用户态程序源码（hello.S / spin.S / usr.ld）
tools/mkfs_qfs.py QFS 镜像打包器（与内核结构体逐字节一致）
kernel/pmm.c     物理页位图分配器
kernel/vmm.c     自建四级页表（HHDM + 内核映像）
kernel/fb.c      帧缓冲文字终端
kernel/format.c  kprintf（串口与屏幕双写）
kernel/serial.c  COM1
kernel/timer.c   PIT
kernel/keyboard.c PS/2 键盘
tools/genfont.py 从 TTF 生成 8x16 位图字体头
tools/smoke.py   QEMU 冒烟测试（0.1）
tools/smoke02.py QEMU 冒烟测试（0.2 第一批：vmm / ist）
tools/smoke03.py QEMU 冒烟测试（0.2 第二批：ring3 / syscall）
tools/smoke04.py QEMU 冒烟测试（0.2 第三批：桌面 / 鼠标 / 调度）
tools/smoke05.py QEMU 冒烟测试（0.2 第四批：qfs / ELF 加载 / ring3 抢占）
tools/smoke02.py QEMU 冒烟测试（0.2：页表 / 双重错误）
```

字体由 `tools/genfont.py` 在构建时生成（`kernel/font8x16.h`），不随仓库携带第三方字体二进制。

## 0.2 第八批：服务注册表与第一个 ring3 驱动

- 服务注册表 `kfile_register / kfile_connect`，系统调用 11 / 12，按名字找端点而不是记 fd 号。
- 键盘驱动下沉：内核只转发原始扫描码，`kbdsvc.qe` 在 ring3 做 Shift 与字符映射，
  `kbcli.qe` 用 `svc_connect("kbd")` 取字符流；控制台 `svc FILE` 启动并交出键盘。
- 系统调用 13 `set_nonblock`、14 `sleep`；`sched_sleep_from()` 不走重试路径。
- 任务槽回收（死槽复用）+ `vmm_destroy_space()` 按 `PTE_OWN` 软件位回收用户页与页表。
- 修掉内核管道无写者导致驱动秒退、`all` 跑完槽位耗尽两个 bug。

详见 `docs/QK-0.2-第八批.md`。

## 0.2 第九批：鼠标驱动下沉 ring3

- AUX 原始字节走 fd 3 交给 `moused.qe`，包组装、符号扩展、按键位全在用户态。
- 驱动把解好的 `dx dy btn` 记录从 fd 4 交回内核，内核只剩 `mouse_apply()` 挪光标。
- 同名服务 `"mouse"` 供应用订阅，`mousecli.qe` 用 `svc_connect("mouse")` 取事件流。
- `kfile_give_pipe_at()` 支持指定落点，控制台 `ms FILE` 一次交出两条通道。
- 修掉"默认 fd 3"写成 `FD_BASE+3` 导致管道落到 fd 6、汇流管道缺读端导致写被丢两个 bug。

详见 `docs/QK-0.2-第九批.md`。

## 0.2 第十批：文件系统下沉 ring3

- TSS 加 IO 位图，ring3 只放行 ATA 端口 `0x1F0..0x1F7` / `0x3F6..0x3F7`。
- ATA PIO 与 QFS（超级块、文件表、写路径、mkfs）整体搬进 `fsd.qe`，内核删除
  `kernel/ata.c` 与 `kernel/qfs.c`。
- 内核侧 `fsrpc.c`：44 B 请求 / 64 B 答复两条管道 + 64 KiB 窗口，`sti; hlt` 轮询等答复。
- `fsd.qe` 用 `objcopy` 内嵌进内核镜像，`elf_load_blob()` 直接装载，解决"文件服务不能从盘上加载"。
- `qfs_*` API 名字不变，`gui.c` / `elf.c` / `file.c` 不改逻辑，背后全换成 RPC。
- 修掉窗口被当成连续物理内存导致超过 4 KiB 读错的 bug。

详见 `docs/QK-0.2-第十批.md`。

## 路线

| 版本 | 目标 |
|---|---|
| 0.1 | 可引导骨架：串口、帧缓冲、中断、物理内存、panic |
| 0.2 | 虚拟内存、内核线程与 ring3 进程、上下文切换、调度、自带桌面 |
| 0.3 | 每任务独立地址空间、窗口内容裁剪、微内核闭环：同步 IPC + 事件、init 服务、用户态串口驱动，内核不再直接碰硬件 |
| 0.4 | 文件系统写路径、每任务独立地址空间、文件服务下沉到 ring3、BL 编译器接管一个内核模块 |

内核边界从 0.1 就固定：内核只做**调度、IPC、内存、中断转发**四件事，驱动与文件系统一律 ring3 服务。这是后面加宏内核变体、加异构、加 Linux 兼容层都不需要推倒重来的前提。

Linux 兼容走源码级优先、二进制兼容后置（syscall 翻译层 + ELF 装载钩子），不把 Linux 内核塞进来。

## 第十一批：ring3 画布

- 系统调用 15 `sys_surface(w,h)`：给调用者分一块最多 384 KiB 的像素内存，映射在 `0x7000000`，页表项带 `PTE_OWN`，任务退出自动回收。
- 新增窗口 `App (ring3 surface)`：把这块内存逐点贴到屏幕上，用户程序自己决定画什么。
- `paint.qe`：ring3 演示，写流动彩色方块 + 滚动亮条；截图见 `build/s5-28-paint.png`。
- 图形合成器与 shell 仍在内核，下一批再搬。

## 第十二批：整块屏幕交给 ring3

- 系统调用 16 `sys_screen_map(&info)`：帧缓冲 1000 页映射到 `0x8000000`，一个进程独占；17 `sys_screen_release()` 归还。
- 控制台命令 `wm`：挂起内核绘制，跑 `wm.qe`；它退出后内核自动收回并整屏重绘。
- `wm.qe`：ring3 窗口管理器，自带 5×7 字库，画顶栏 / 窗口 / 帧计数器 / 进度条 / 任务栏。截图 `build/s5-30-wm.png`。
- 坑：`fb_phys_range()` 给的是 HHDM 虚拟地址，填页表前必须减去 `hhdm_offset()`，否则是 `err=0xf` 保留位缺页。

## 第十三批：输入也交给 ring3

- `kernel/event.c`：16 字节记录 `{type,a,b,c}` 的事件管道；`type 1` 键盘 ASCII，`type 2` 鼠标绝对坐标 + 按键位。
- 键盘 IRQ、鼠标解包路径各推一份事件；`wm` 命令把读端下发到 fd 5（`event_arm`）。
- `wm.qe` 重写：非阻塞读事件、画自己箭头光标、标题栏拖拽、点击置顶、命令行 help/ver/clear/quit。
- 截图：`build/s5-31b-drag.png`（拖拽 + 焦点）、`build/s5-31-wm.png`（help 回显）。

## 第十四批：用户态读文件 + 开机自举

- 系统调用 18 `fs_list`、19 `fs_read`、20 `fs_stat`：内核只转发到 fsd.qe，文件逻辑仍全在 ring3。
- `wm.qe` 终端支持 `ls` 与 `cat FILE`（超过 44 列自动折行）；链路 wm.qe → syscall → fsrpc → fsd.qe → ATA。
- 盘上存在 `wm.boot` 时开机直接把屏幕与输入交给 `wm.qe`；`quit` 后回内核默认桌面。
- 坑：占屏判定要记住 wm 任务号，不能看 `screen_owner()`（wm 还没 map 时会误判成已退出）。

## 第十五批：文件系统变成 ring3 服务

- `fsd.qe` 自己开两条管道，把两端登记为 `fs.req` / `fs.rep`；任何 ring3 程序 `sys_connect` 后就能读文件。
- 协议 44 B 请求 / 64 B 答复头：`1 INFO`、`2 LIST`（回 `name size\n` 文本）、`3 READ`（`off`/`len`，单次 ≤ 3000 B）。
- 写 / 删 / mkfs 不对普通客户端开放（`-5`），仍走内核私有通道。
- 内核系统调用 **18/19/20 全部废除**（`-38 ENOSYS`），`libc` 里 `sys_fs_*` 三个封装删除：内核不再有任何"替用户读文件"的入口。
- 修错：`MAX_PIPES` 8 → 16（否则 fsd 两条常驻管道挤掉驱动场景）；wm 终端 18 行 / 760×640→640×660 并加裁剪框，文字不再画到别的窗口上；fsd 启动 `printf` 参数修正。
- `wm.qe` 的 `ls` 超出补 `... MORE`，`cat` 按偏移分块读（≤32 KiB），50 列折行。
- 截图：`build/s5-33-ls.png`、`build/s5-34-cat.png`、`build/s7-3-autowm-ls.png`。

## 第十六批：内核里一个界面都不留

- `gui.c` / `gfx.c` / `event.c` 移出编译，`fb.c` 只报显存信息，`keyboard.c` / `mouse.c` 只往管道塞原始字节：ring 0 没有界面、没有 shell、没有键位表。
- `main.c` 只 `sched_spawn("init")` 后空转；新增 `kernel/init.c` 负责按序拉起 `fsd.qe` → `kbdsvc.qe` → `moused.qe` → `wm.qe`，并在它们死掉时重启。
- 驱动变成两个 ring3 服务：`kbd`（扫描码→字符）、`mouse`（PS/2 包→像素），`wm.qe` 用 `sys_connect` 连。
- 新增系统调用 21 `sys_display`、22 `sys_tasks`。
- 新增 `console` 服务：libc 的 `printf` 写进 wm 的终端窗口，`run hi.qe` 的输出现场可见。
- `fsd` 的 WRITE / DEL / MKFS 要口令 `0x5A17`；wm 终端有 `write` / `rm` / `mkfs` / `disk` / `tasks`。
- 修：`pipe_init` 顺序导致键盘管道被 fsd 抢读（wm 收不到键）；`clear` 残留旧字；长行不折行；`disk` 读错字段。

## 第十七批：三层缺口一次补齐，微内核收口

- **机制层**：内核不再有文件客户端（所有 `.qe` 内嵌成 blob，`sys_spawn` 查内存表；`fsrpc.c` 的 `qfs_*` 薄壳全删）；进程有父任务、退出码、`wait` 收尸；抢占按 `prio` 0..3 选最高；`futex` 睡/叫；`spawn_image` 带参数；`brk`；栈基址 `rdtsc` 随机。
- **硬件层**：新增 `rtc.c`（CMOS 真实时间）、`acpi.c`（FADT → SLP_TYPa，关机/重启）、`pci.c`（0xCF8/0xCFC 扫总线）。
- **安全层**：`EFER.NXE` + `PTE_NX`，ELF 按 `PF_W`/`PF_X` 分权（W^X）；`CR4[20]` SMEP（CPU 不支持就跳过）；内核与用户程序都开 `-fstack-protector-strong`，自带 `__stack_chk_guard` / `__stack_chk_fail`；`0x5A17` 硬编码口令下线，改成开机向内核领 `sys_fs_key()`。
- 新系统调用 23..34：`spawn_image` / `wait` / `setprio` / `futex` / `args` / `time` / `power` / `pci` / `cap_admin` / `cap_check` / `brk` / `fs_key`。
- wm 终端新增 `time` / `pci` / `power off` / `power reboot`。
- 修：W^X 把 `.data` 锁成只读导致 wm 启动即 `#PF`（重切用户链接脚本成两个 PT_LOAD）；授权字 32 位对 16 位比较永远不等；`pci.c` 的 `"\n"` 字面量；清壳时误删 `fs_call`。

## 第十九批：把缺口清账

APIC/IOAPIC 接管中断（8259 退回备用）、内核堆自旋锁、dmesg 环形日志与 `klog` 系统调用（35）、匿名 `mmap`/`munmap`（36/37）、共享地址空间线程（40）、`getuid`/`setuid`（38/39）、终止型信号 `kill`（41）、`clock()` 读 TSC（42）、资源上限整轮上调（文件 512、句柄 16、管道 32×8 KiB、任务 32 槽），并修掉 `FD_TASKS` 写死 12 导致的越界。

明确不做的：SMP 启动 AP、ATA DMA、USB、网卡、KASLR、VFS 目录树 —— 原因写在 `docs/QK-0.2-第十九批.md` 第十节，不是漏掉的。

## 第十八批：把上一批的口子缝上

- `futex` 超时接通：任务加 `futex_state`，`sched_block_timed_from` 带超时；**返回必须走 `rip -= 2` 重试**，否则阻塞回来的 `rax` 是调用号（实测拿到 26）。
- `sys_setprio(tid, prio)`：`tid<=0` 是自己，动别人要 `wm`/`init` 的管理能力。
- wm 的 `run FILE [ARGS]` 改成「fs 分块读整份镜像 → `spawn_image` → 带参数」，主循环用 `sys_wait_nb` 收尸并打印 `EXIT TASK nn CODE xx`。
- `enable_smap()`：`CPUID.(7,0):EBX[20]` 支持才开 `CR4[21]`；内核本来只通过 HHDM 物理地址碰用户页，不需要满屏 `stac/clac`。
- 用户态 `sc4/sc6` 内联汇编改 `"+a"(rax)` + `rcx/r11` clobber。
- 新增自检程序 `fut.qe`（futex 超时、setprio、args、brk）。
- 明确不做：真 KASLR（limine 头版本过老、内核非 PIE）、SMP/APIC-IOAPIC、USB/AHCI/网卡 —— 都是 0.3 的独立批次。

## 第二十批：命令行版——shell 搬进 ring3

用户拍的板：内核里不许带界面，命令行版也得是 QK 自己跑起来的，不是 Linux 底座。

- 新增 `boot/usr/c/kshell.c`（`kshell.qe`）：全屏字符 shell，`sys_screen_map` 拿整块帧缓冲，
  8x16 点阵自己点，光标自己画，滚屏自己搬，内核一帧不画。
- 命令：`ls` / `cat FILE` / `write FILE TXT` / `rm FILE` / `run FILE [ARGS]` / `tasks` / `time` /
  `pci` / `dmesg` / `ver` / `clear` / `power off|reboot` / `quit` / `help`。
- 文件全走 ring3 服务：连 `fsd.qe` 的 `fs.req` / `fs.rep`，内核里没有 `open`/`read`（返回 ENOSYS 是设计）。
- `init` 改成「有 `kshell.qe` 就先把屏交给它，没有才回 `wm.qe`」，崩溃一样自动拉起。
- 顶栏固定显示 `QUIDDRE VEK OS 0.2 | QK 0.2 (BASIS) | RING3 SHELL`，开机 banner 出自 shell 自己。
- 顺带补了 `readdir` 系统调用（43）和 `qfs_list_names`，给内核侧自检留个口子；shell 的 `ls` 走的是 fs 服务。

## 第二十一批：网络栈第一段（链路层到 UDP）

第十九批写着"网卡不做"，这一批把它做了——浏览器要联网，绕不过去。

- `kernel/net.c`：e1000（82540EM 家族）驱动，MMIO BAR0 映 64 KiB、`CTRL.RST` 复位、
  `SLU|ASDE` 拉链路、收发各 32 项环、每项一整页缓冲、关中断纯轮询、MAC 取 `RAL0/RAH0`。
- ARP：请求/应答/8 项表；ICMP：echo request/reply，identifier `0x514B`。
- UDP + DHCP 客户端：DISCOVER/REQUEST 重发，`xid` 混淆，选项 1/3/6。
  坑：QEMU slirp 对 DISCOVER 直接回 ACK、不给 OFFER，状态机放宽到"ACK 带地址即成立"。
- DNS：只问 A，处理压缩指针与 CNAME，源端口走 40000+。
- 新增 `pci_cfg_read/write`、`pci_find_nic()`，网卡定位留在 `pci.c`。
- 开机起 `netd` 自检线程（`net_task`）：DHCP → ping 网关 → 解析 example.com / www.baidu.com，
  结果全打在串口。没有网卡就整段跳过，单机桌面不受影响。

实测（QEMU pc + e1000 + slirp）：

```
[net] nic 8086:100e at 0:3.0 bar0=febc0000
[net] up: mac 52:54:00:12:34:56 link=1
[net] dhcp ack (server skipped offer) 10.0.2.15
[net] addr 10.0.2.15/255.255.255.0 gw 10.0.2.2 dns 10.0.2.3
[net] ping gw ok
[net] dns example.com = 104.20.23.154
[net] dns www.baidu.com = 182.61.200.110
```

明确没做：TCP、分片重组、ARP 老化、IPv6、中断收包（`netd.qe` 下沉时再改）。

详见 `docs/QK-0.2-第二十一批.md`。

## 第二十二批：TCP 与第一个 HTTP 请求

- `kernel/tcp.c`：4 个连接槽、每槽 16 KiB 接收缓冲；主动连接三次握手、停等发送（1460 字节/段，
  800 ms RTO、最多 5 次重发）、只接按序段、重复与乱序段回当前 ACK、FIN/ACK 关闭；校验和带伪首部。
- `net.c` 新增 `net_ip_send()` 与 `next_hop()`：目的不在本网段时把帧交给网关，IP 目的地址不变。
  这是第一版连不上任何外网地址的真正原因。
- `tcp_selftest()`：解析 example.com → 连 80 → `GET / HTTP/1.0` → 打印状态行与正文开头。

实测：`[http] example.com 888 bytes, status: HTTP/1.1 200 OK`。

明确没做：拥塞控制、窗口缩放、SACK、乱序重组、TLS、HTTP/1.1 分块。

详见 `docs/QK-0.2-第二十二批.md`。

## 第二十三批：TLS 1.3 与第一页 HTTPS

- `kernel/crypto.c`：SHA-256 / HMAC / HKDF-Extract / HKDF-Expand-Label / AES-128 /
  GCM / X25519 / 随机数，五组标准向量开机自检。
- `kernel/tls.c`：TLS 1.3 客户端，只支持 `TLS_AES_128_GCM_SHA256` + x25519；
  ClientHello（SNI、key_share、ALPN）、握手密钥调度、服务器 Finished 校验、
  应用密钥切换、`tls_https_get()`。
- 修了 `hkdf_expand_label` 把 HKDF-Expand 写成裸 SHA-256 的错——PRK 没参与，
  握手第一块加密记录必然解不开。
- **不做证书验证**，日志每行都写 `cert NOT verified`。

实测：`[https] example.com 888 bytes, status: HTTP/1.1 200 OK`、
`[https] www.baidu.com 1533 bytes, status: HTTP/1.0 200 OK`。

明确没做：TLS 1.2、会话恢复、0-RTT、ChaCha20、证书链验签。

详见 `docs/QK-0.2-第二十三批.md`。

## 第二十四批：证书链验证

- `kernel/pk.c`：2048 位大数、CIOS Montgomery、模幂与模逆；P-256 / P-384 的
  Jacobian 点运算与 ECDSA 验签；RSA PKCS#1 v1.5 验签。
- `kernel/crypto.c`：追加 SHA-384 / SHA-512。
- `kernel/x509.c`：DER 零拷贝解析、拼链、逐级验签、内置根锚定、
  SAN 域名比对（含单层通配）。
- `kernel/roots.c`：16 张公共根 + 1 张测试环境网关根（每次命中都标
  `TEST-ENV alb gateway, NOT a public CA`）。
- `tls.c`：验 CertificateVerify（证明服务器持有叶子私钥）、检验完整证书链，
  失败即断；日志不再出现 `cert NOT verified`。

实测：`[x509] tamper test: tampered=rejected restored=trusted`，
`chain TRUSTED ... (CN=example.com)` 之后仍拿到 888 字节的 200 OK。

明确没做：有效期（内核无 RTC）、吊销、RSA-PSS、Ed25519。

详见 `docs/QK-0.2-第二十四批.md`。

## 第二十五批：qbrowser.qe，第一个第一方浏览器

- `boot/usr/c/qbrowser.c`：HTTP 响应解析（含 chunked）、HTML 掏正文（跳 head/script/style）、
  30 个实体 + 数字实体、UTF-8 折行（中文双列宽），整页画进应用窗口。
- `kernel/proc.c`：46 号系统调用 `https(url, buf, cap)`——ring3 取页的唯一入口，只认
  `https://`；内核侧代跑 TLS 1.3 与证书链验签，验不过就不给页。
- `kernel/net.c`：`net_wait_ready()`；`net_pump()` 加收环互斥（两个任务同时收环会抢包）。
- `kernel/tls.c`：`tls_https_get()` 加互斥锁（TLS 客户端是单实例静态状态）。
- `kernel/sched.c`：任务内核栈 16 KiB → 64 KiB（验签链把 16 KiB 吃穿，表现为 GP）。
- `boot/usr/c/dsk.c`：桌面菜单第四项 = Quiddre 浏览器。
- `tools/test_qbrowser.c`：主机端解析层单测，喂真实响应文件，不用跑 QEMU。
详见 `docs/QK-0.2-第二十五批.md`。

## 第二十六批：明文、跳转、解压、翻页

- `boot/usr/c/qinflat.c`：自己写的 RFC 1951 inflate（stored/fixed/dynamic 三种块），
  gzip 头解析 + CRC32/ISIZE 校验 + zlib 头识别；缓冲写满按"截断但可用"处理，不整页丢弃。
  同一文件里带 `qb_url_join()`（绝对 / 站内绝对 / 协议相对 / 相对 四种 Location）。
- `boot/usr/c/qbrowser.c`：页面缓冲 16 KiB → 64 KiB；`hdr_get()` 取头字段值；`main()`
  支持 `http://` 与 `https://`、最多 5 跳重定向、gzip/deflate 解压、`from=N` 分页
  （一页 150 行）；页脚按 scheme 写明"证书链已通过验签"或"明文连接，链路上没有保护"。
- `kernel/proc.c`：46 号系统调用接受两种 scheme，cap 上限 32768 → 65536，按 scheme
  分流 `tls_https_get()` / `http_get()`。
- `kernel/tcp.c` / `kernel/tls.c`：请求头加 `Accept-Encoding: gzip`；`http_get()` 对外可见。
- `tools/test_qbrowser.c`：加 URL 拼接 6 例与解压 4 例（含截断用例）。
详见 `docs/QK-0.2-第二十六批.md`。

## 第二十七批：窗口输入通道（键、鼠标、滚轮）

- `boot/usr/c/kbdsvc.c`：补 PgUp 0x19 / PgDn 0x1A。
- `kernel/mouse.c`：IntelliMouse 协商（200/100/80 采样率 + id 探测），id=0x03 才走 4 字节包；`mouse_wheel()` 取滚轮增量。
- `kernel/proc.c`：58 号系统调用 `mouse_info()`（bit0 滚轮可用）；修管道零长度写被误判
  "缓冲满"导致进程永久挂起的老 bug。
- `boot/usr/c/moused.c`：按滚轮可用决定 3/4 字节包，滚轮写成 `{3, -z, x, y}` 进 mouse 服务。
- `boot/usr/c/dsk.c`：窗口新增 `in`（送输入的写端），`app_launch` 后连 `<svc>.in`；
  焦点判定、客户区命中测试、键盘整键转发、滚轮与左右键转发；`term_feed` 支持 0x0C 清屏。
- `boot/usr/c/qbrowser.c`：改交互式——抓帧排版 + 整帧重画、地址栏编辑、回车取页、
  PgUp/PgDn 翻页、方向键与滚轮滚动；地址栏首个字符清掉"当前页地址"。
详见 `docs/QK-0.2-第二十七批.md`。

## 第二十八批：浏览器排版第一级（层级、样式、链接可点）

- 窗口文本通道加行内格式：零宽控制字节 `0x01/0x02` 粗体、`0x03/0x04` 链接色、
  `0x05/0x06` 标题色；`term_out()` 折行时按零宽透传。
- `boot/usr/c/dsk.c`：新增 `draw_rich()`，粗体用同字形右移 1px 复打，不另建字体。
- `boot/usr/c/qbrowser.c`：标题层级（h1 双线居中 / h2 居中带单线 / h3 起加粗）、
  粗体、`ul`/`ol` 列表（行首落 `- ` 或 `1. `、按层计数）、引用块 `| `、`<pre>` 保留换行；
  链接收进链接表并按 `qb_url_join()` 解析，页面里上链接色。
- 链接交互：`Tab` 循环选中，页脚显示第几条；地址栏未编辑时回车打开选中链接。
- 行尾格式标记与空格在 `flush_line()` 里剪掉，空锚点不留垃圾行。
详见 `docs/QK-0.2-第二十八批.md`。

## 第二十九批：浏览会话（后退前进、刷新、标签页）

- `boot/usr/c/kbdsvc.c`：Alt+←/→ 发 `0x1C/0x1D`、F5 发 `0x1E`、F3 发 `0x07`、
  Alt+T 发 `0x0B`、Alt+W 发 `0x0F`；功能键与 Alt 组合不再混进字符流。
- `boot/usr/c/qbrowser.c`：历史栈 `g_hist[32]`（后退过再导航砍掉前向分支、栈满前移）；
  标签页 `g_tab[4]`（只存地址，切回重取页，新标签是空白页）；
  `open_page()` 统一取页/排版/记账；页脚显示「标签 n/N · 历史 i/n」与快捷键行。
详见 `docs/QK-0.2-第二十九批.md`。

## 第三十批：浏览历史与书签落盘（外壳当文件代理）

- `kernel/file.c`：名字服务槽位 `SVC_SLOTS` 8 → 24。8 个已经被 fs 与各窗口占满，
  浏览器注册输入通道 `app3.in` 会静默拿 -2（窗口照画、键盘全哑）。
- `boot/usr/c/dsk.c`：新增文件代理段——`dsk.rq` / `dsk.rp` 一对管道，
  请求 `{op,len,name[40]}` + 变长体，答复 `{status,len}` + 数据；
  op 1 读、op 2 写，写用外壳自己的 `g_admin` 键。
  注意管道方向：客户端拿到的端点不翻面，所以 `dsk.rp` 必须挂**读端**，外壳留写端。
- `boot/usr/c/qbrowser.c`：`px_call` 客户端 + `px_call_wait`（开机头几秒 fsd 还在
  内存盘上，`-30`/`-4` 按 80 ms × 30 次重试等真盘就位）；`hist_save/hist_load`
  走 `browser.hist`（每行一个地址），`bmk_save/bmk_load` 走 `browser.bmk`（`地址\t标题`）。
  `Alt+B` 存当前页、`Alt+L` 开书签列表页 `about:bookmarks`（直接拼 frame，条目进链接表）。
- `boot/usr/c/kbdsvc.c`：Alt 组合扩到 t/w/b/l。
- 验证：额外挂一块 QFS 盘（`-drive file=qfs.img,if=ide`）连续启动两次，
  第二遍 `hist_load n=41` 读回第一遍写的两条历史，`bmk_frame n=1` 读回书签。
详见 `docs/QK-0.2-第三十批.md`。

## 第三十一批：文件协议收成一份公共头

- `include/qkfs.h`：`qk_fsreq`(60) / `qk_fsrep`(64) / `qk_proxreq`(48) / `qk_proxrep`(8)、
  操作码 `QK_FS_*`、错误码 `QK_FS_E*`、服务名 `fs.req`/`fs.rep`/`dsk.rq`/`dsk.rp` 的唯一出处；
  四个 `_Static_assert` 编译期卡住布局。
- `Makefile`：内核与用户态两套编译参数都加 `-Iinclude`，同一份头两边共用。
- `kernel/fsrpc.c`、`boot/usr/c/fsd.c`、`dsk.c`、`qbrowser.c`：
  删掉各自的 `fsreq/fsrep` 与 `pxreq/pxrep` 抄本，改 `#include "qkfs.h"`；
  `op == 1/2` 换成 `QK_PROX_READ/WRITE`。
- 字节宽度与枚举数值一个字没动；挂前一批的 QFS 盘跑浏览器，
  取页正常、`历史没存上` 不再出现，盘上 `browser.hist` / `browser.bmk` 条目仍在。
详见 `docs/QK-0.2-第三十一批.md`。

## 第三十二批：删书签、清历史

- `boot/usr/c/kbdsvc.c`：Alt+D 发 `0x04`、Alt+H 发 `0x05`（低区码最后的干净空位）。
- `boot/usr/c/qbrowser.c`：`bmk_drop()/bmk_remove()`——列表页删 Tab 选中那条、
  普通页按地址删当前页，删完立即落盘；`Alt+H` 清空历史并重写 `browser.hist`。
- 空表也写：`hist_save()/bmk_save()` 在长度为 0 时补一个空行，避开 fsd 对
  0 字节写不落地的问题；`hist_load()` 本来就不计空行，行为不变。
详见 `docs/QK-0.2-第三十二批.md`。

## 第三十三批：网卡搬家的第一步（netd.qe 只读探测）

- 新增系统调用：61 `pci_nic(uva)`（拷网卡 PCI 条目给用户）、62 `dma_alloc(pages, *phys)`
  （分连续物理页 + 清零 + 映射进调用者，回写物理地址；窗口 `0x24000000` 起，与
  `mmio_map` 的 `0x20000000` 段错开）。
- 新程序 `boot/usr/c/netd.c` → `netd.qe`：拿 BAR0 → `mmio_map` 128 KiB → 读 RAL0/RAH0
  拼 MAC、读 STATUS 看链路 → `dma_alloc` 两块连续页做读写自检。
  **只读，不复位、不开 RX/TX**：内核 `net.c` 此刻还在用同一张卡发包。
- `boot/usr/c/libc.c/.h`：`sys_pci_nic` / `sys_dma_alloc` 封装；`kernel/init.c` 在 kbdsvc
  之后拉起 `netd.qe`。
- 坑：e1000 寄存器不是挤在开头，`RAL0` 在 `0x5400`，第一次只映射 8 KiB 直接踩空页错误，
  映射长度改成 128 KiB。
- 验证：`mac 52:54:00:12:34:56`、`status … link up`、`dma va 24000000 phys 001b8000`
  读写自检 ok，且同盘内核取页照常（只读探测没打扰内核）。
详见 `docs/QK-0.2-第三十三批.md`。

## 第三十四批：网卡真正搬进 netd.qe

- 驱动整段搬进 `boot/usr/c/netd.c`：复位、MAC、MTA、RCTL/TCTL、16+16 描述符环、收发。
- 内核只剩 `kernel/netcli.c` 的两个原语，`g_nic == 3` 表示"网卡在 netd 那边"。
- 新增 `include/qknet.h`（`qk_netreq/qk_netrep/qk_netinfo`，`QK_NET_SEND/RECV/INFO`）。
- 三个坑：调度器没起来就拉 ring3 进程（netd 落 task 0 永不调度）；报文体读漏
  `g_rx` 残留；PCI 总线主控没开（DMA 读不到缓冲，TDH 却照常前进）。
- 验证：DHCP/ping/DNS/HTTP 714 字节/TLS 1301 全套通过，`rx=70 tx=36`，无超时。
详见 `docs/QK-0.2-第三十四批.md`。

## 第三十五批：ARP/UDP/DHCP/DNS 搬进 netd.qe

- `include/qknet.h` 加 `QK_NET_ARP/DHCP/DNS/PING` 与 `qk_netipinfo`（16 字节）。
- netd 里长出完整 IP 层：ARP 表、IPv4 头、UDP、DHCP 客户端、DNS 解析、ICMP echo，
  等包用自带的 `rx_once()`，超时用 `sys_sleep`。
- 内核只剩四个服务原语；`net_dhcp()` 抄四元组，`net_resolve/net_ping` 转发，
  `net_ip_send()` 仍拼 IP 头但下一跳 MAC 问 netd 要。
- 坑：DHCP 答复忘填 `rep.len`，netd 明明 ack 了、内核却报失败。
- 验证：DHCP/ping/DNS/HTTP 714 字节/TLS 1301 全通，`rx=48 tx=25`。
详见 `docs/QK-0.2-第三十五批.md`。

## 第三十六批：进程内定时器（uptime_ms）

- 新增 63 号系统调用 `uptime_ms()`，libc 里 `sys_uptime()`，返回开机毫秒数。
- netd 的超时从"数轮次"改成真毫秒：ARP 1s、DHCP 总 6s（每秒重发）、DNS 每次 3s、ping 2s。
- 日志带上时间：`[netd] dhcp ack … (1971 ms)`、`起来了…（开机 16 ms）`。
- 这是把 TCP 搬进 netd 的前置条件：RTO 必须踩真时间，不能靠轮次估。
详见 `docs/QK-0.2-第三十六批.md`。

## 第三十七批：网络环，netd 主动投帧

- 新增 `include/qknetring.h`：18 页共享内存，32 槽（每槽 4+2048 字节），
  单生产者/单消费者，满了丢新帧并计 `dropped`。
- 64 号系统调用 `net_ring()` 把环映射到 `0x26000000`；netd 启动时挂上。
- netd 的 `frame_in` 只把 TCP 帧推进环，ARP/ICMP/UDP 仍自己处理；
  内核 `net_service_recv()` 先弹环，环空再退回老 `QK_NET_RECV`。
- 坑一：管道空读会 `block_retry` 挂起任务，netd 一直睡在 fd 3 上、根本不读网卡
  → 补 `sys_set_nonblock(3, 1)`；坑二：`net_pump` 与 `net_recv_frame` 把收帧计数加了两遍。
- 验证：`rx == pushed == 23`、`dropped=0`、HTTP 714 字节、TLS 通过。
详见 `docs/QK-0.2-第三十七批.md`。

## 第三十八批：内核睡在帧上

- `sched_block_timed(chan, ms)`：内核上下文里带超时阻塞，可被 `sched_wake` 提前叫醒。
- `netring_have()` / `netring_chan()`；65 号系统调用 `net_wake()`，netd 每投一帧叫一次。
- 全部等待点（ARP/ping/DNS/DHCP、TCP 四处、TLS 一处）换成 `net_wait(ms)`：
  先抽干环，环空才睡，醒来再抽。超时放宽到 20 ms，只当保险丝。
- 实测一次取页的等待次数 836 → 107~241，`woken` 证明被帧叫醒的路径真的走到。
- 顺带发现旧账：b54 自身就有约 1/6 的偶发 `connect timeout`（基线 5/6，b55 也是 5/6），
  与唤醒通道无关，已记录待查。
详见 `docs/QK-0.2-第三十八批.md`。

## 第三十九批：connect timeout 查到底

- 现象：约 1/6 的开机取页失败，netd 整场只推 2 帧、几乎不空转，三次连接全超时。
- 定位：抓包显示 SYN-ACK 几十微秒就回来了；是 netd 的空转被 `sys_sleep(1)`
  拖到 200 ms 一轮，SYN-ACK 压在网卡环里过期。
- 修法一：netd 空闲先连转 64 轮再睡，轮询数从 1~2 升到 3.4 万~24 万。
- 修法二：`kernel/netcli.c` 加 `g_net_lock`，串行化所有对 netd 的请求，防答复串台。
- 修法三（放弃）：环空主动要帧——答复超时会让请求/答复永久错位，更糟。
- 验证：十六次取页 connect timeout 归零，取页 7~11 秒不变慢。
详见 `docs/QK-0.2-第三十九批.md`。

## 版权

© 2026 Quiddre (LZM). All Rights Reserved. 30 年不闭源。

代码以 MIT 许可证开源，见 `LICENSE`。

## QK 0.3 撤一串帧（b163）：RtlUnwind 与链式续段

b162 撤一帧，这版撤一串：从当前帧一路往外撤到指定边界，再把寄存器装回去跳进续点
（真 Windows 的 `RtlUnwind` 也不返回）。读侧补了链式续段（`UNW_FLAG_CHAININFO`）、
`SAVE_XMM128/FAR`、`PUSH_MACHFRAME`；新桩 `RtlUnwindCtx(ctx, frame, ip)` 撤完走一段
汇编跳板恢复 `rax..r15` 与 `xmm6-15`、换 `rsp`、`jmp` 到 `target_ip`。

样本 real9 搭真调用链：launcher 把栈切到自备假栈，逐层 `call` 三层，各层 push/sub
自己的寄存器与栈，最里面那层把现场交出去。层2 的表拆成链头 + 续段，层3 存了个
xmm6，另有一个假机器帧单独考解释器。

两个坑：`CountOfCodes` 数的是**槽**不是码条（层3 五条码占六槽，写 5 会漏掉最后
那条 `push rbp`，`Rip` 取到存旧 rbp 的格子变成栈地址）；`UNW_FLAG_CHAININFO` 是
Flags 的第 2 位、即首字节 bit5，判断写在 `u[0] & 4` 上永远不成立。

判据：`机器帧五样都从栈上取出来了（对）`、三轮撤帧 `0x14000501d → 0x14000400e →
0x14000300e`、`撤了几轮 3`、`rbx/rsi/rdi = 0x0a0a…×3`、`xmm6 回来 0x1234567890abcdef`、
`停在 launcher 帧底（对）`。自检 4/4，ISO 23740416。细节见 `docs/QK-0.3-撤一串帧.md`。

## QK 0.3 真展开（b162）：RtlVirtualUnwind 撤一帧

b161 查出 `UNWIND_INFO` 只是数了数，这版逐条解释并执行展开码，`RtlVirtualUnwind`
真能把一帧撤回去：非易失寄存器从栈上找回来、`Rsp` 退到调用者、`Rip` 摆成返回地址、
`EstablisherFrame` 交出去。

写侧 `mkpdata.py` 改成多函数版：按段名约定收条目（`.qkfn` 无展开码、`.qkfn2` 六条
带 rbp 帧指针），`.pdata` 按 `Begin` 升序、`UNWIND_INFO` 贴后。挂载位置按"装得下就放"
挑 `.rodata` → `.reloc` → `.idata`——样本一长 `.rodata` 常被字符串挤满。段名比较
必须先削尾点，`startswith(".qkfn")` 会把 `.qkfn2` 认成 `.qkfn`。

读侧 `qk32_vunwind` 实现 PUSH_NONVOL / ALLOC_SMALL / ALLOC_LARGE / SET_FPREG /
SAVE_NONVOL，XMM 类只跳槽位。三个坑：naked 蹦床搬不动 8 个参数（改挂 `ms_abi`
直连）、真实栈的返回地址槽落在调用者红区里会被编译器复用（改自备假栈采样）、
逐字符写判据会被别的进程日志插进来还丢字节（改一次 `int $0x80` 整块写）。

判据：`假栈 R 0x1400055a0`、`展开后 Rip 0xaabbccdd`、`Rsp/EstablisherFrame
0x1400055a8`、`rbx/rsi/rdi 0x2222/0x3333/0x4444`，四条结论全"对"。自检 4/4，
正式包 1487 ms 取回 94 字节，ISO 23738368。细节见 `docs/QK-0.3-真展开.md`。

## QK 0.3 异常表（b161）：认了 .pdata，但还不展开

数据目录第 3 项（异常表）以前只当普通段拷进去，连表头都不看。这版认表：核
`RUNTIME_FUNCTION` 的范围、点一遍 `UNWIND_INFO` 的四字节头、数出多少条带
`UNW_FLAG_EHANDLER`，再给 `RtlLookupFunctionEntry` 一个真实现——按 RVA 查表、
把 `ImageBase` 写回调用方，查不到回 0（叶子函数本来就没表项）。

表还是链接后手工挂的：gcc 在 Linux 上产 `.eh_frame`，`ld -m i386pep` 不翻译成
`.pdata`。`tools/mkpdata.py` 在最后一个 `.rodata` 尾部塞 12 字节 RUNTIME_FUNCTION
加 8 字节 UNWIND_INFO、改 `dir3`、撑 vsize。`qk_probe` 给它独占一个 `.qkfn` 段——
本想用 `asm` 标签标函数末尾，结果 gcc 把顶层 asm 排到了 `.text` 开头（`0x0`）。

两个坑值得记：COFF 符号表指针在 `lf+12` 不在 `lf+8`（那是 TimeDateStamp）；改
Flags 时行尾注释把 `+ struct.pack(handler)` 吃了，UNWIND_INFO 短 4 字节，bytearray
切片赋值顺手把整个文件缩了 4 字节，`.idata` 前移、导入描述符错位，装载直接 bail(14)。

判据：`异常表：1 条，可用 1 条，有处理器 1 条`、样本打出 `查表拿到 0x140004050`、
`RUNTIME_FUNCTION：Begin 0x2000 End 0x2010 Unwind 0x405c`、`UNWIND_INFO 版本 1，
标志 1`、`表外地址查表回 0`。自检 4/4，正式包 2496 ms，ISO 23734272。
细节见 `docs/QK-0.3-异常表.md`。

## QK 0.3 TLS 目录（b160）：顺手抓到 PE 头没映射

PE 第 9 项数据目录 `.tls` 一直是空的。这版补上：`load_image` 读目录、`sys_mmap`
分块、拷 raw、找空 TLV 槽、把槽号写回 `AddressOfIndex`，`bail()` 里随镜像回收。
样本的目录不是链接器给的——gcc 在 Linux 上产不出 PE 那套 TLS 模型，所以链接完由
`tools/mktls.py` 手工挂：第二个 `.rodata` 尾空档塞 40 字节目录 + 16 字节模板，
`.bss` 尾部划 8 字节当索引槽，改数据目录第 9 项，两个段的 vsize 一起加。

真正的收获在别处。`real6.exe` 自己按 PE 头找目录，却打「没有 TLS 目录」——因为
mono 装载时只拷段体，**PE 头不属于任何段，从来没进过镜像**。程序读自己的
`e_lfanew` 读到零。真加载器会把 `SizeOfHeaders` 那块一起映射，补上之后立刻认出来。

判据：`TLS 目录：raw 16 字节 + 零填 8，块 0x4100000，索引 0`、样本打出
`目录 RVA 0x3023`、`AddressOfIndex 里写着 0`、`TlsGetValue(0) = 0x4100000`、
`镜像 raw 首 8 字节 0x534c544b51 与块首一致`、`零填区非零 0 个`（`QKTLS` 小端）。
自检总账 4/4，正式包 1502 ms，ISO 23734272。细节见 `docs/QK-0.3-TLS目录.md`。

## QK 0.3 CRT 开局件（b159）：别倒在门口

真 msvcrt 的 `mainCRTStartup` 在调 `main` 之前要摸一堆东西。这版补了十七个名字：
`TlsAlloc`/`TlsFree`/`TlsGetValue`/`TlsSetValue`（mono 里八个槽的进程内表）、
四个临界区函数（40 字节头清零，Enter/Leave/Delete 空实现）、`GetSystemInfo`
（按 Win64 布局填 48 字节：页 4096、单处理器、粒度 64 KiB）、`GetStartupInfoA`、
`GetVersion`、`GetCurrentProcess`/`GetCurrentThread`/`GetCurrentProcessId`、
`GetACP`、`IsProcessorFeaturePresent`、`GetEnvironmentVariableA`。仍是零个新 syscall。

如实记两条边界：这是**进程级单线程** TLS 语义（一个 PE 镜像就是一个 task，还没有线程
这层），PE 的 `.tls` 目录（`AddressOfIndex`、回调）这一版没解析，`__declspec(thread)`
那条路没通。

判据：`real5.exe`（9553 字节，15 项导入）打出 `TlsAlloc -> 槽 0`、`TlsGetValue=0x1234567890ab
对得上`、第二个槽 1 不撞、临界区四连过、`SYSTEM_INFO` 页 4096/1 个处理器/粒度 65536、
`STARTUPINFOA.cb = 68`、`GetVersion = 0xa00`、代码页 936；第八轮再跑 b158 那套并以
`ExitProcess` 收尾；自检 4/4；正式包 tlsd 1416 ms。细节见 `docs/QK-0.3-CRT开局件.md`。

## QK 0.3 命令行与常用桩（b158）：能点名装任意 exe

`sys_args`（27 号）一直躺在内核里没接。这版接上：mono 的参数首词是 `*.exe` 就装它，
整行原样当命令行（`GetCommandLineA` 交的就是这行）；没点名才跑自检那几轮。
自证不靠手敲——mono 读盘上的自己再 `spawn_image(img, len, "real4.exe")`，
子实例的 `sys_args` 真的读到 `real4.exe`，走的是内核全链路。

同时补了十五个 KERNEL32 名字：`GetStdHandle`、`WriteConsoleA`、`Sleep`、`GetTickCount`、
`VirtualAlloc`/`VirtualFree`、`GetCommandLineA`、`GetModuleHandleA`、
`GetLastError`/`SetLastError`、`lstrlenA`、`ExitThread`、
`GetProcessHeap`/`HeapAlloc`/`HeapFree`，全走 QK32_CALL，内核 syscall 号一个字没动。

三个坑：`STD_OUTPUT_HANDLE` 是 `0xFFFFFFF5`，桩里读成 64 位 `long` 就成了 4294967285，
比 `-11` 永远不成立、整行静默不输出；`GetCommandLineA` 起初是空串（init 拉起没参数）；
512 字节输出缓冲被中文撑爆、`pc()` 到上限静默丢字符，把一段判据吞掉。

判据：子实例打出「命令行点名装：real4.exe」，`Sleep(30)` 差 30 ms、`VirtualAlloc` 给
`0x4100000` 且写 0x514b4d4f4e4f 读回校验过、`GetModuleHandleA(0)=0x140000000`、
`GetCommandLineA="real4.exe"`、`lstrlenA=9`，父收尸退出码 0；自检 4/4；
正式包 tlsd 1466 ms。细节见 `docs/QK-0.3-命令行与常用桩.md`。

## QK 0.3 导入库（b157）：gcc 代码走 IAT 调到位

上一版缺的是 import library——`dlltool` 装不上，mingw 也装不上。这版反过来做：
先造一个只有导出表的假 `KERNEL32.dll`，让 `ld -m i386pep --dll --out-implib`
自己吐出标准 import library（`.idata$2/$4/$5/$6/$7` 那套，含 `__imp_WriteFile`）。
源码侧把 `__declspec(dllimport)` 手写成"从 `__imp_X` 槽取地址再间接调"，
于是 gcc 编的代码能沿着 `.idata` 一路调进 QK 的桩。

撞上一个真坑：mono 的 Win32 桩按**微软 x64 约定**读 `rcx/rdx/r8/r9`，而本机 gcc
只会 SysV，`h` 拿到的是第四个参数，`WriteFile` 静悄悄返回 0、一句都不打；
调用点标 `__attribute__((ms_abi))` 把参数搬对之后才通。

判据：第六轮装 `real3.exe`（5297 字节，`.idata` 140 字节、导入 `ExitProcess`/
`WriteFile` 两项），IAT 填 2 项，打出「REAL3.EXE 走 IAT 调的 WriteFile，真链接器 +
真导入库」；第五轮 `real.exe` 改成写完返回，判据变 `第五轮返回 0`；自检 4/4；
正式包 tlsd 1370 ms 取回 94 字节。细节见 `docs/QK-0.3-导入库.md`。

## QK 0.3 真链接器 PE（b156）：GNU ld 链出来的东西能装能跑

手写字节拼的 PE 不算"别人的编译器产物"，这版拿真工具链做了一次：gcc 编 ELF 目标，
`ld -m i386pep` 直接链成 PE32+。mingw 装不上（apt 源被内网代理挡在 192.168.254.x），
但 binutils 的 ld 带 PE 模拟器，所以这条路走得通，缺的只是 `dlltool` 生成的导入库。

两个必须加的开关：`-mcmodel=large`（ImageBase 0x140000000 超出 32 位有符号绝对寻址，
不然链接器报 relocation truncated），以及 `objcopy` 删掉 `.comment`/`.note.*`
（ld 把 `.comment` 摆到 0x200000000，在 ImageBase 之外两 GiB，按段拷体会踩空）。
成品四段：`.text 0x1000 / .rodata 0x2000 / .idata 0x3000(空) / .reloc 0x4000`，
SizeOfImage 0x5000，4807 字节。

mono 加第五轮 `run_from_disk("real.exe")`。它放在最后，因为真 PE 末尾是 `exit(0)`，
一调 mono 任务就结束了。实测装载到 0x140000000，打出「REAL.EXE 由 GNU ld 直接链接出来，
mono 装起来了」，然后 `[user] mono exit(0)`。

顺带修了 fdtest 的误判：句柄池是全局的，mono 在这项自检跑到一半被 exit 带走时，池子从
28 掉到 26，原判据 `leaked != before` 会当成泄漏。改成只抓"多出来"，少了打印一句说明。
自检回到 4/4。详见 `docs/QK-0.3-真链接器-PE.md`。

## QK 0.3 从盘上装 exe（b155）：mono 不再只认内置样本

盘上放了一份 `demo.exe`，`mono` 按名字把整份文件读进 1 MiB mmap 缓冲（每次 3000 字节
连读），再交给装载器跑。`demo.exe` 与内置样本刻意不同：前缀串、写盘名字、入口返回值
都不一样，日志一眼能看出装的是哪份。`Makefile` 多一条规则生成它，`--add demo.exe:` 进
`build/qfs.img`，开机就在盘上。

顺带补了 PE 列目录那一套：`FindFirstFileA / FindNextFileA / FindClose`，把 `QK_FS_LIST`
回的 `名字 大小\n` 文本解析成 32 项表，填 `WIN32_FIND_DATAA`（属性 0x20、大小在 28/32、
文件名在 44）。fs 收发也收成一条 `fs_req()`，读文件与列目录共用。

这版撞出一个真 bug：第三轮"整份拒"发生在镜像已映射之后，直接 `return 15` 没还页，
于是第四轮的首选基址 `map_at` 回 `-17`。给装载器加了 `bail(code)` 统一出入口，
映射成功就登记、所有失败路径都从它出去，改完第四轮回到偏差 0。

实测：目录 32 项、从盘读到 3072 字节、装载到 0x140000000、入口返回 0，
打得 `DEMO.EXE 从盘上跑起来：` 与 `DEMO WROTE THIS FROM DISK`；前三轮照旧 29/29/拒，
自检 4/4，正式包 tlsd 自证 1368 ms，ISO 23717888 字节。详见 `docs/QK-0.3-从盘上装-exe.md`。

## QK 0.3 写磁盘（b154）：PE 往 QFS 里写文件并回读

写盘得带管理员键，应用拿不到（直接发 `QK_FS_WRITE` 就是 `-13`），所以 mono 的
`WriteFile` 走桌面开的代理服务 `dsk.rq / dsk.rp`：句柄 1/2 还是标准输出，文件句柄
先攒进 4 KiB 本地缓冲，`CloseHandle` 时一次性交给桌面代写。mono 比桌面早拉起
（task 10 对 task 11），落盘前会等代理上线。

顺带把 fsd 的内存盘后端放开了：ISO 上那份 16 MiB 的 `qfs.img` 在内存里本来就是可写的，
以前明确回 `-30 EROFS`。现在写文件就是往 `MOD_VA + start*512` 拷、表与超级块写回内存，
掉电即失，ISO 每次启动都从干净镜像开始，自检可重复。

样本第五版加第二段：`CreateFileA(mono_out.txt, GENERIC_WRITE)` → `WriteFile` →
`CloseHandle` → 再开只读句柄读回来。踩的坑是句柄从 1 起，撞上"1 = stdout"，
表现为 `落盘 0 字节`、内容跑去了串口；改成伪句柄 `下标 + 0x100` 才对。

实测两轮都 `落盘 29 字节 -> mono_out.txt`、回读打出 `MONO WROTE THIS LINE VIA QFS`、
入口返回 29；自检 4/4，正式包 tlsd 自证 2184 ms，ISO 23709696 字节。
详见 `docs/QK-0.3-写磁盘.md`。

## QK 0.3 读磁盘（b153）：PE 从 QFS 里读文件

`mono.qe` 这一版让 PE 按 Windows 的方式读盘：`CreateFileA` → `ReadFile` → `CloseHandle`
（三个 QK32_CALL，mono 内实现），读到的内容再用 `WriteFile` 打出去。样本第四版多了
`.data` 段（256 B 缓冲 + 文件名字符串）与一条 `p_prefix` 重定位，2560 字节。

顺带把文件服务的并发问题正面修了：`fs.rep` 只有一条，桌面和 mono 同时挂请求时
谁先读谁拿走别人的答复——第一轮第二轮 `ReadFile` 报的 `-31` 就是读到了桌面存设置的
ENOSPC。改成客户端发请求前用 9 号 `sendfd` 把自己的答复端交给 `fsd`，各答各的；
老客户端不送就还走共享那条。配套让 10 号 `recvfd` 在非阻塞管道上返回 `-11`，
否则 `fsd` 每轮探测会把自己屏死。

实测两轮加载都返回 200（读 200 字节、写 200 字节），第三轮导入名改成 `WriteFilX` 仍被拒；
新增"连读 6 次 readme.txt：成功 6 次"作为并发自证。自检 4/4，正式包 tlsd 自证 1821 ms，
ISO 23703552 字节。详见 `docs/QK-0.3-读磁盘.md`。

## QK 0.3 内核导出表（b152）：符号解析不再硬编号

新增 90 号 `abi_find(name,len)`：按名字反查冻结表，命中返回号、没有返回 -2，
内核缓冲区里比，名字从用户态拷进来。顺手把表里的洞补了——`2 exit`、
`13 set_nonblock`、`14 sleep`、`15 surface`、`16 screen_map`、`17 screen_release`，
开机自报从 78 个号变成 82 个（0..90）。`mono.c` 的 QK32 层改成一张
`Win32 名 -> (QK 名, 桩, 号槽)` 的表，装载时向内核问号再填 IAT；桩从号槽
读号（反汇编可见 `mov g_write_nr(%rip),%eax`），号对不上就整份拒。
实测点名 `read=0 write=1 exit=2 sleep=14 map_at=89 abi_find=90 nosuch=-2`，
导入链 `WriteFile=write 号 1`，三轮仍全过。详见 `docs/QK-0.3-内核导出表.md`。

## QK 0.3 导入表（b151）：PE 可以调 KERNEL32.dll 了

样本不再自己 `int 0x80`，改成 `call qword ptr [rip + disp]` 走 IAT 调
`KERNEL32.dll` 的 `WriteFile`。加载器读数据目录第 1 项，走描述符 → ILT →
`hint/name`，把 IAT 槽填成 QK 的裸桩函数地址（先重定位、后填 IAT，因为桩地址
是运行期绝对值）。名字不认识或按序号导入一律整份拒掉，不填 0。
三轮实测：首选基址落位（偏差 0）、搬地址加重定位（偏差 -5301600256）都返回 77
（消息字节数，由 WriteFile 桩写出去）；第三轮把导入名改成 WriteFilX 被拒。
自检 4/4，正式包 tlsd 自证 1514 ms。详见 `docs/QK-0.3-导入表.md`。

## QK 0.3 高地址段（b150）：PE 首选基址能落在 0x140000000

真 exe 的首选基址是 5 GiB 那一档，QK 的匿名映射区只有 64 MiB，装不下。这一版加 89 号
`map_at(uva, len, prot)`：按指定地址映射，只放行匿名映射区与高地址段
（`0x100000000..0x8000000000`），代码/栈/堆/网络环一律不许落；37 号 `munmap` 同步放宽，
让高地址块还得掉。加载器改成首选基址优先、落不上才退回 mmap 加重定位。
踩的坑值得记：`map_at` 一开始写在 88 号，而 88 已被 `surface_list` 占了，跑出来的错误是
`-13 权限不足`——syscall 号冲突不会报错，只会报成另一个调用自己的错误码。改到 89 一次就对。
两轮实测：首选基址落位（入口 0x140001000）与落不上搬走再重定位（delta 负五亿多字节）
都返回 76。详见 `docs/QK-0.3-高地址段.md`。

## QK 0.3 MONO 第二块（b149）：PE 装进地址空间并跑起来

`mono.qe` 从"只读头"进到"真执行"：`sys_mmap(size_image, 7)` 拿一块 RWX，按段拷体，
按 `.reloc` 的 DIR64 修地址，再把 `actual + AddressOfEntryPoint` 当函数指针调用。
`tools/mkpe.py` 生成带真机器码的 PE32+ 样本（`mov rsi, imm64` 那一条带 DIR64），
样本走 QK 的 `int 0x80` 写串口后 `ret`，返回值就是 write 的字节数。
自证做成两轮：第一轮 `delta = 0`，第二轮先占住首选地址、拿到镜像后把占位块还掉，
使旧首选地址变成空地——重定位若失效，样本指针就落到空地，`write` 返回负数而不是 76。
实测两轮都返回 76，DIR64 真的把 imm64 修成了新地址。dsk 自检总账仍 4/4。
详见 `docs/QK-0.3-MONO-第二块.md`。

## 第四十八批（b65）：netd 那条路也能报 recv 轮次

74 号加第 12 个 op（`QK_NET_TCP_STAT`，体出 `{rounds, slow}` 各 4 字节小端），把 netd 进程里那份
TCP 状态机的 recv 计数交出来；8139 走本地桥时交的是内核那份。tlsd 自证末尾打一行。
顺手踩掉一个字节序坑：netd 的 `wr32` 是大端，直接用它写这 8 字节，用户侧读出 2768240640 轮。
正式 ISO 实测：e1000 178 轮 / 3371 ms，rtl8139 46 轮 / 1015 ms，轮数与耗时严格线性——
每轮都睡满 20 ms，说明慢的根源是服务器分段下发，不是本机唤醒粒度。
8139 首连失败九次未复现；ARP 300 ms 无应答与 `tcp open 失败` 两条路径都挂上了可辨认打印。
详见 `docs/QK-0.2-第四十八批.md`。

## 第四十七批（b64）：8139 也报中断，recv 有常驻数字

8139 初始化一直写着 `IMR = 0`（纯轮询），来帧没人叫，只能等下一次 `wait_ms(20)` 睡醒。
这批把它的中断线也挂上（`ISR` 写清、`IMR = 0x0005`，`netirq_install` 回落 `pci_find_rtl`），
实测 `[netirq] irq 11 hooked for 8139`、统计行 `irq=1(line 11)`。
`qktcp_recv` 加常驻计数（累计轮次 / 50 轮空转次数）并修正口径：轮数 ≠ 墙钟。
8139 挂中断后自证仍 1440~1725 ms，说明剩下的是等服务器分段下发，不是本机唤醒粒度。
详见 `docs/QK-0.2-第四十七批.md`。

## 第四十六批（b63）：挥手不再死等一秒

`qktcp_close` 原来发完 `FIN|ACK` 不管有没有 ACK 都睡满 1000 ms、最多三轮，一次取页光收尾就 1~3 s。
改成盯 `snd_una`，FIN 被确认立刻收工：close 从约 1000 ms 掉到 22 ms。
74 号的统计也按 op 拆开（open/send/recv/close 各自计次与耗时，自证前清零）。
e1000 路径整段自证从 3876~7200 ms 降到 1440~2014 ms；剩下的开销全在 recv（等服务器数据）。
详见 `docs/QK-0.2-第四十六批.md`。

## 第四十五批（b62）：自证三重试 + 分项计时，量出 RPC 单次 370 ms

`tlsd` 自证改成先解析再取页、最多三次、失败退避 1 s；`ktlshim` 每次 74 号调用都记时间，
收尾打「请求 N 次、合计 M ms」。实测 e1000 路径自证 3876 ms / 10 次 RPC 3765 ms（每次约 377 ms），
rtl8139 本地桥 1556 ms / 1400 ms（每次约 140 ms）；DNS 热后只有 20 ms，不是瓶颈。
瓶颈坐实在「每次 RPC 在 qktcp 里 20 ms 一觉地转七八轮」，下一批修这条唤醒通道。详见 `docs/QK-0.2-第四十五批.md`。

## 第四十四批（b61）：tlsd 开机自证

tlsd 服务态起身先自己取一次 `https://example.com/`，把「没人问就不知道通不通」堵上
（b60 之前那几条 https 日志其实是内核 TLS 自检打的，自检撤出开机流程后退化机器彻底哑了）。
自证一跑就炸出三个真问题：tlsd 被挂在「链路 up」那一刻拉起来（DHCP 还没完成，`g_ip` 是 0.0.0.0）、
74 号只接 TCP 让 ring3 的 DNS 掉进 default 回 -95、`net_resolve` 的「1 成功」约定被判反。
另给 DNS 加重入锁（`net_task` 自检与 tlsd 自证会互吃答案）。清掉全部 .o 整编一次后
ISO 23627776 字节，顺带把上一批那 278 KiB 体积差查清是增量构建没重编 blob。详见 `docs/QK-0.2-第四十四批.md`。

## 第四十三批（b60）：DMA 能还了，网卡交回内核也不用白等

`dma_alloc` 的 32 个槽位从硬轮转变记账制，新增 77 号 `dma_free(va,pages)` 配套 `pmm_free_contig`。
netd 驱动不了网卡时不再停机，改成回 `status=-3` 让内核立刻走兜底（省掉原来的 36 s 白等）。
兜底路径（e1000 直连 / rtl8139）把 `qktcp` 状态机重新接上，74 号 `net_call` 按 `net_local_nic()`
分到本地 `tcp_user_bridge`，tlsd 在退化机器上也能起来。rtl8139 明文取页连跑 3/3，
e1000 回归 3/3。详见 `docs/QK-0.2-第四十三批.md`。

## 第四十二批（b59）：TCP 搬进 netd

`kernel/qktcp.c` 把 TCP 状态机写成宿主无关的一份，内核与 netd 各编一份：
内核只剩 `tcp_*` 四个门面（走 8~11 号 `QK_NET_TCP_*` 请求），netd 里 `qktcp_init` 之后
段直接进同进程状态机，网络环随之退役成纯唤醒通道（`pushed=0`）。
`net_call_ms()` 让取页按自己的超时报数，不再被写死的 4 s 顶破。
10 连跑 + 正式 ISO 三次冒烟全过，ISO 23842816 字节。详见 `docs/QK-0.2-第四十二批.md`。

## 第四十一批（b58）：死等加期限 + 证书有效期接 RTC + 启动竞态

netd 的所有等待改挂网络环（`read_body_t` 500 ms 期限，半截帧回 `-2` 不硬发）；
x509 新增证书有效期校验（UTCTime / GeneralizedTime 解析 + `rtc_read` 取今天，RTC 不可信则放行）；
文件服务启动失败的真凶查清是内核的 fd 3/4 被 fsd 自己的管道抢走，改成内核 hold→安置 fd→`sched_go` 放行，
`self=8` 六连一致。正式 ISO 23605248 字节，三次冒烟全过。详见 `docs/QK-0.2-第四十一批.md`。

## 第四十批（b57）：网卡中断

e1000 中断挂进内核（`kernel/netirq.c`，IRQ 11，读 ICR 清中断再 `sched_wake`），
netd 空闲不再空转，改睡在环通道上（66 号 `net_ring_wait(ms)`，8 ms 保险丝）。
顺手修掉三个真 bug：用户任务带着 cr3=0 被调度（0x1000000 取指缺页）、
netd 的 `set_nonblock(3,1)` 被管道交接抹掉（`kfile_set_nonblock_task`）、
只在空闲分支收帧会饿死。`polls` 从 3.4 万~24 万降到 500~1300。详见 `docs/QK-0.2-第四十批.md`。
