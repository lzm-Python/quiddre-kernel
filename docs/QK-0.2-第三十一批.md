# QK 0.2 (Basis) 第三十一批：文件协议收成一份公共头

日期：2026-12-24

## 一、这批做的事

第三十批把外壳的文件代理做通了，代价是同一套 `fsreq/fsrep` 结构在四个地方各抄一份：

| 位置 | 抄的是什么 |
|---|---|
| `kernel/fsrpc.c` | 内核侧的客户端（`sync`/`lookup`/`read` 都走它） |
| `boot/usr/c/fsd.c` | 服务端 |
| `boot/usr/c/dsk.c` | 外壳侧客户端（菜单、文件管理、代理转发） |
| `boot/usr/c/qbrowser.c` | 代理协议 `pxreq/pxrep`（形状和 fs 协议一致，但名字不同） |

改一个字段要改四处，漏一处就是"结构对不上、服务端把名字读成半个 URL"这种
最难查的错。这批把它们收成 `include/qkfs.h`，一份定义，四处 `#include`。

## 二、头里有什么

```c
struct qk_fsreq { unsigned op, off, len, flags; char name[40]; unsigned pad; };      /* 60 */
struct qk_fsrep { int status; unsigned len, files, total, used; char model[41];
                  unsigned char pad[3]; };                                          /* 64 */
struct qk_proxreq { unsigned op, len; char name[40]; };                              /* 48 */
struct qk_proxrep { int status; unsigned len; };                                    /* 8 */
```

外加：

- `QK_FS_INFO/LIST/READ/WRITE/DEL/MKFS/CFG/RENAME`（1~8，和 fsd 的枚举号一一对应）
- `QK_FS_EOK/ENOENT(-4)/EACCES(-13)/EROFS(-30)` 三个常见码
- 服务名 `QK_FS_SVC_REQ "fs.req"`、`QK_FS_SVC_REP "fs.rep"`
- 代理服务名 `QK_PROX_SVC_REQ "dsk.rq"`、`QK_PROX_SVC_REP "dsk.rp"`、
  `QK_PROX_MAX 16384`、`QK_PROX_READ/WRITE`

**布局在编译期卡住**，谁改坏直接编不过：

```c
_Static_assert(sizeof(struct qk_fsreq) == 60, "…");
_Static_assert(sizeof(struct qk_fsrep) == 64, "…");
_Static_assert(sizeof(struct qk_proxreq) == 48, "…");
_Static_assert(sizeof(struct qk_proxrep) == 8, "…");
```

60 / 64 是这套协议一直以来的数字，也是 `fsd` 里 `sizeof(struct fsrep)` 直接当
答复长度写进管道的地方。这几个 assert 就是把"口头约定"变成"编不过"。

## 三、改动清单

- `include/qkfs.h`：新增，全部结构的唯一出处。
- `Makefile`：内核与用户态两套编译参数都加 `-Iinclude`，两边引的是同一个文件。
- `kernel/fsrpc.c`：删本地 `struct fsreq/fsrep` 与 `enum FS_OP_*`，改 `#include "../include/qkfs.h"`，
  调用点改名 `QK_FS_*`。
- `boot/usr/c/fsd.c`：同上；`serve_user` / `serve_kernel` 里全部换成 `struct qk_fsreq`。
- `boot/usr/c/dsk.c`：同上；顺带把 `PROX_MAX` 换掉，`prox_do()` 里的 `op == 1/2`
  改成 `QK_PROX_READ/WRITE`。
- `boot/usr/c/qbrowser.c`：`pxreq/pxrep` 换成 `qk_proxreq/qk_proxrep`，
  `px_call(1/2, …)` 换成 `QK_PROX_READ/WRITE`。

改的是名字，不是行为：字节宽度、字段顺序、枚举数值一个字都没动。

## 四、验证

- 内核与四个 `.qe` 全部编译通过，四个 `_Static_assert` 全部成立。
- 桌面 ISO 重出（23416832 字节）。
- 挂一块已有的 QFS 盘（前一批写的），临时开窗跑一次浏览器：
  - `[web] 窗口已连上，等键`
  - 取页正常（`CN=example.com` 三处 TLS 验签照旧）
  - **没有出现 `[web] 历史没存上`** —— 说明走公共头之后读写照样成功
- 盘上核对：`browser.hist`、`browser.bmk` 的条目还在。

验证用的那行"临时开窗"已撤，正式 ISO 里没有它（桌面上仍走图标/双击/菜单三个入口）。

## 五、顺带的好处

- 以后加操作码（比如 `FS_OP_STAT`）只改一个头，四处同时生效。
- `netd.qe` 下沉时要用的新协议（网络请求/答复）可以照这个模子加进同一个头，
  不用再各抄一份。
- `-Iinclude` 定下来之后，公共头有了固定落脚点，不用再往 `boot/usr/c/` 里塞。

## 六、没做到 / 边界

- 内核侧 `osapi` 里那几个 `qfs_*` 包装函数（`qfs_read_file` 之类）还在 `fsrpc.c` 里，
  没拆成单独的头；它们和这套结构无关，只是上层 API。
- 协议里 `pad` 字段保留着，没有换成真正的版本号 / 能力位；想做兼容得另行设计。
- 代理和 fs 协议字段形状相同但没有合并成一个类型——它们语义不同（一个是"替我读写盘"，
  一个是"直接读写盘"），合成一个以后容易混着用。
- 网络栈还在 ring0，`netd.qe` 下沉没动工；这批只是把协议基础收拾干净。
