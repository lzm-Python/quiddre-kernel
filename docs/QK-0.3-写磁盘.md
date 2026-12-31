# QK 0.3 写磁盘（b154）：PE 能往 QFS 里写文件并回读

b153 让 PE 读到了盘上的文件，这一版补写方向：`CreateFileA(name, GENERIC_WRITE)` →
`WriteFile` → `CloseHandle` 落盘 → 再开一个只读句柄读回来，内容一致。

## 一、为什么写盘要绕一圈

`fsd` 的 `QK_FS_WRITE` 只认外壳手里的管理员键（`g_admin`，`sys_fs_key()` 给的那把），
ring3 应用直接发就是 `-13 EACCES`。这是有意的边界：应用没有写盘权。

合法的路是桌面开的代理服务 `dsk.rq` / `dsk.rp`（b47 就给浏览器历史准备的）：

- 请求 = `struct qk_proxreq{op, len, name[40]}`（48 字节）+ `len` 字节内容，op 1 读 2 写
- 答复 = `struct qk_proxrep{status, len}`（8 字节）
- 桌面收到后用管理员键代发 `QK_FS_WRITE`，`QK_PROX_MAX` 16384

所以 mono 的 `WriteFile` 从"一条 syscall"改成 `QK32_CALL`：

- 句柄 1/2（标准输出）→ 直接 `sys_write(1, ...)`，和以前一样打串口
- 文件句柄且写模式 → 追加进本地 4 KiB 缓冲，`*written = n`，返回 1
- 只读句柄或没打开写 → 返回 0

`CloseHandle` 才是真正落盘那一刻：把缓冲整份交给桌面写代理。mono 比桌面早拉起
（init 顺序：mono 是 task 10，dsk 是 task 11），所以落盘前会等：600 轮 × 5 ms，
代理连不上（`-9`）就重试，等到桌面起来为止。

## 二、fsd 侧：内存盘可写了

第一次跑就撞上 `-30 EROFS`——这台机器没挂硬盘，`fsd` 挂的是 ISO 上的
`/boot/qfs.img`（limine 读进内存的 16 MiB，`MOD_VA = 0x6000000`），
原来这个后端明确只读。

现在放开：ramdisk 也是一块可写内存，写文件就是往 `MOD_VA + start*512` 拷，
表与超级块写回 `MOD_VA`（`tbl_write_mem`）。代价要说清：**掉电即失**，
ISO 每次启动都从干净镜像开始，所以自检可以反复跑、结果稳定。
`RENAME` 那条 `-30` 也去掉了（它只改目录项，跟着一起走 `qfs_sync`）。

ATA 后端没动。这次没验证到它：`probe_disk` 在 170 秒里没轮上，日志只有
`[fsd] ramdisk mounted`。

## 三、样本第五版

`tools/mkpe.py` 加第二段流程，`.data` 从 0x200 扩到 0x240：

| 偏移 | 内容 |
| --- | --- |
| 0x000 | 256 B 读缓冲 |
| 0x100 / 0x104 | ReadFile 的 n / WriteFile 的 w |
| 0x108 | `p_prefix`（DIR64 重定位目标） |
| 0x120 | 「PE 读到了 readme.txt：」 |
| 0x160 | `readme.txt` |
| 0x1B0 | 「PE 写盘并回读：」 |
| 0x1D0 | `mono_out.txt` |
| 0x1F0 | 「MONO WROTE THIS LINE VIA QFS」 |

机器码两段：先按 b153 读 `readme.txt` 打出来，再
`CreateFileA(mono_out.txt, 0x40000000)` → `WriteFile` → `CloseHandle` →
`CreateFileA(mono_out.txt, 0)` → `ReadFile` → 打到串口，`eax` 返回回读到的字节数。
样本 3072 字节。

## 四、踩的坑：句柄 1 撞上标准输出

第一版句柄是"表下标 + 1"，用完 `readme.txt` 释放下标 0，第二段写文件拿到的还是下标 0，
句柄就是 1——正好撞上 mono 里"1 = stdout"的约定。现象很闷：串口打出了要写进盘的那行字，
`[mono] 落盘 0 字节`，盘上什么都没有。

句柄改成伪句柄 `下标 + 0x100`（Windows 里真实句柄也不是 1 起）。读、写、关三处反解
统一 `h - 0x100`。

## 五、实测

```
[mono] 落盘 29 字节 -> mono_out.txt
[mono] 入口返回 29，镜像 20480 字节这就还掉
PE 写盘并回读：
MONO WROTE THIS LINE VIA QFS
[mono] 三轮都通过：搬地址、按偏差重定位、导入表填 IAT；不认识的符号被拒
[mono] 连读 6 次 readme.txt：成功 6 次，答复各走各的
[dsk] 自检总账：4/4 通过，0 失败
```

两轮加载（首选基址落位、偏 -5301600256 重定位）都写进去、读回来，入口返回 29。
正式包 tlsd 自证 2184 ms、94 字节、首行 `HTTP/1.1 200 OK`。ISO 23709696 字节。

## 六、留下的口子

- 写缓冲 4 KiB，超过就截断（`n` 会被钳住，`*written` 也如实报钳后的量）。
- 一个 PE 同时只能有一个写句柄在攒内容（`g_wfd`）；开第二个会先把第一个落下去。
- ramdisk 写入不掉电保存；ATA 可写路径这次没走到。
- `FindFirstFile/FindNextFile` 还没有，PE 列不了目录。
- mono 还是跑内置样本，不能按路径装载盘上的真 exe。
