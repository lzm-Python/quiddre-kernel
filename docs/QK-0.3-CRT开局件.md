# QK 0.3 · CRT 开局件（b159）

b158 之后，`mono.qe real4.exe` 能把一个 Win32 程序装起来跑完。但真 msvcrt 的
`mainCRTStartup` 在调到 `main` 之前，还要摸一堆东西：TLS 槽、临界区、`SYSTEM_INFO`、
`STARTUPINFOA`、版本号、进程线程号、代码页。少一个，装载器就在门口整份拒掉。
这一批把这十几件补齐——**目的是让程序别倒在门口，不是假装全部支持**。

## 一、TLS 槽：八个槽的进程内表

`TlsAlloc/TlsFree/TlsGetValue/TlsSetValue` 落在 mono 里的 `g_tlv[8] + g_tlv_used[8]`：

- `TlsAlloc` 找最小空闲槽返回下标（满了回 `-1`，就是 `TLS_OUT_OF_INDEXES`）；
- `TlsSetValue(i, v)` / `TlsGetValue(i)` 读写；没分配的槽一律回 0；
- `TlsFree(i)` 清槽。

这是**进程级单线程语义**：QK 的任务模型里一个 PE 镜像就是一个 task，还没有"线程"
这层东西，所以不做"每线程一份"。等真做线程再改，现在不假装。

PE 的 `.tls` 目录（数据目录第 9 项、`AddressOfIndex`、回调）这一版**没解析**，
如实记在这儿——用 `__declspec(thread)` 编出来的程序会走这条路，还没通。

## 二、临界区：占位但要写干净

单核抢占式内核，临界区暂时没有真互斥要做。但 `InitializeCriticalSection` 不能只
"返回 0" 就走——调用方后面还会按结构体字段去摸。所以按 Win64 的 40 字节头，
把它整块清零，其余三个（Enter/Leave/Delete）空实现返回 0。

## 三、SYSTEM_INFO / STARTUPINFOA / 版本号

`GetSystemInfo` 按 Win64 布局填 48 字节：

| 偏移 | 字段 | 值 |
|---|---|---|
| 0 | wProcessorArchitecture | 9（AMD64） |
| 4 | dwPageSize | 4096 |
| 8 / 16 | lpMinimum / lpMaximum | 0x10000 / 0x7fffffffffffull |
| 24 | dwActiveProcessorMask | 1 |
| 32 | dwNumberOfProcessors | 1 |
| 36 | dwProcessorType | 8664 |
| 40 | dwAllocationGranularity | 0x10000 |
| 44 / 46 | wProcessorLevel / Revision | 6 / 1 |

`GetStartupInfoA` 清 68 字节并把 `cb` 填成 68；`GetVersion` 回 `0x00000A00`（10.0，
build 先当 0）；`GetCurrentProcess` 回 -1、`GetCurrentThread` 回 -2（都是伪句柄）、
`GetCurrentProcessId` 回 1、`GetACP` 回 936（跟盘上文件名一路的 GBK）、
`IsProcessorFeaturePresent` 一律 0、`GetEnvironmentVariableA` 回 0（还没有环境块）。

## 四、踩的坑：两个百分号

生成裸蹦床时把 `%rsp` 写成了 `%%rsp`（那是 printf 家族的转义，C 源码里没有这层），
clang 直接报一屏 `invalid register name`。十六个蹦床全一样，`sed` 一次全换掉。

## 五、判据

自检版（`/tmp/m159_2.log`）：

```
[mono] === 第七轮：CRT 开局件（TLS 槽、临界区、SYSTEM_INFO） ===
[mono] IAT 填好 15 项
REAL5.EXE 摸一遍 CRT 开局件
  TlsAlloc -> 槽 0；TlsSetValue=1；TlsGetValue=0x1234567890ab 对得上
  再要一个 -> 槽 1（两个槽不撞）
  TlsFree 两个槽 -> 1 / 1
  临界区：初始化、进入、离开、删除各一遍 -> 过
  SYSTEM_INFO：页 4096 字节，处理器 1 个，分配粒度 65536
  STARTUPINFOA.cb = 68
  GetVersion = 0xa00，进程号 1，代码页 936
REAL5.EXE 收工
```

第八轮再装 `real4.exe`（b158 那一整套），末尾 `ExitProcess` 带走 mono；
自检 4/4。`real5.exe` 9553 字节，15 项导入。

正式包：`[tlsd] 开机自证（第 1 次）：example.com 取回 94 字节，1416 ms，
首行「HTTP/1.1 200 OK」`。ISO 23734272 字节。

顺带一句：自检版里 tlsd 自证从 1466 ms 涨到 8262 ms，因为自检态多了两轮装载在
抢串口和 CPU；正式包不带自检，仍是 1416 ms，不算性能退化。

## 六、还缺什么才算"能跑 msvcrt 出来的程序"

老实列出来，别糊过去：

1. `.tls` 目录解析 + `AddressOfIndex` 写入（`__declspec(thread)` 靠它，b160）；
2. `.pdata` 异常表——现在只是当普通段拷进去，真抛异常没有 SEH；
3. CRT 那一百多个初始化符号（`_initterm`、`_onexit`、`_set_app_type`、
   `_get_initial_narrow_environment`、`__p___argc` …），逐个要么实现要么拒；
4. 堆要能真回收（现在是 128 KiB bump，`HeapFree` 只当收到）。
