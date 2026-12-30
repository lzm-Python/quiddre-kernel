# QK 0.3：把 ring3 画布贴到桌面上（syscall 87 `surface_grab`）

## 问题

`.qe` 程序里 `开画布(320,200)` 以后，像素确实写进了内核给的 surface
（`kernel/surface.c`，`SURF_VA 0x7000000`，一任务一块），但**屏幕上看不见**。

原因是合成器早就没人管了：

- 全仓唯一会把 surface 画到屏幕上的代码是 `legacy/gui.c`（`draw_app_body`，
  旧内核自带 GUI 那套），`legacy/` 不参与编译。
- QK 0.3 起屏幕归 ring3 的 `dsk.qe`（init 用 `start_wm` 拉起，dsk 自己调
  sys 16 `screen_map` 接管帧缓冲）。dsk 只认识自己的窗口，从来不认识 surface。
- 于是 QEMU 里跑一个画布程序，桌面上只会多出一行「后台任务 N 已启动」，
  画布本身在内存里躺着。

## 内核改动

`kernel/surface.c` 新增：

```c
int surface_grab(int caller, uint64_t uva, int cap, int *info);
```

- 取 `surface_first()` 那块活着的画布（有画布且任务还在），
  逐行用 `surface_row()` 拿到内核里的指针，再 `vmm_copy_to_user()`
  抄进调用者缓冲。**不共享映射**：对方任务退出、`vmm_destroy_space` 回收页以后，
  桌面这边不会留一个悬空 PTE。
- `info` 回四个 int：`{tid, w, h, 抄到的行数}`。
- 返回抄到的行数，0 表示「没有画布」或「一行都抄不下」，负数表示失败。

`kernel/proc.c` 新增 syscall 87：

```
surface_grab(uva, cap, info_uva)
```

- 权限只给**屏幕属主**（`screen_owner()`，也就是 dsk）和 admin，
  别人拿 `-13`。
- `cap` 限 1 B ~ 4 MB。

## 桌面改动

`boot/usr/c/dsk.c`：

- `sys_surface_grab()`（`boot/usr/c/libc.c` 里的 sc6(87, …) 封装）。
- 静态缓冲 `g_sv_px[640*400]`（约 1 MB，BSS），每帧调一次 87 把整块画布抄出来。
- `draw_surfaces()` 在 `render()` 里插在**窗口循环之后、`draw_topbar()` 之前**，
  也就是浮在所有窗口之上：
  - 左侧空地摆位（`x=64`，`y=96`，太矮就往上收，最低 56），
    避开终端默认位置（右侧）和中间的核心轨道圈；
  - 圆角卡片底 `0xF4F7FB` + 30 px 标题条 `0xE6EEF7` + 1 px 描边 `0xC6D4E3`；
  - 标题「画布 任务 N 320x200」（`utoa10` 拼数字）；
  - 画布像素**原样贴**（不跑 `lc()` 明暗，程序的颜色就是它自己的颜色）。
- 程序退出 → `surface_drop()` → 下一帧 `surface_first()` 拿到 -1 → 浮窗自己消失。

## QEMU 实测（2026-12-30）

镜像：`qk52.iso`（`show.qe`，320x200，四行中英混排 + 矩形/圆/线 + `睡(20000)`）

- 桌面左上出现「画布 任务 9 320x200」浮窗，里面是程序画的东西：
  标题行、黄字「你好 世界 时间 版本」、蓝框矩形、红圆、绿横线、
  「16x16 点□□□点画」（那三个空格是字库里没有的字，程序里本来就画成空心方块）。
- 动画验证（`qk53.iso`，`anim.qe` 每 400 ms 画一个红方块右移一格）：
  run 后 2.6 s 截第一张，方块在第一格；再等 3 s 截第二张，
  程序已经 `睡` 完退出（终端打印「后台任务 9 已退出，返回码 0」），
  **浮窗同时消失**。

## 没做的事（留给后面）

- 浮窗不可拖、不可缩放、没有最小化按钮 —— 它是一层「预览贴纸」，不是窗口。
- 只显示**第一块**活着的画布；多任务同时开画布时，其余的不上屏。
- 命令行版（`DESKTOP=0`，kshell 优先）里画布仍然看不见：kshell 也要显示画布，
  得让它同样调 87，或者干脆让 kshell 也走 dsk 那套浮层。
- 支持多画布的话，87 要扩成 `surface_grab(tid, …)` 并配一个 `surface_list()`；
  现在只按「第一块」取，够演示用。
