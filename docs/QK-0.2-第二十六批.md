# QK 0.2 (Basis) 第二十六批：浏览器补上明文、跳转、解压、翻页

日期：2026-12-23

## 一、这批做了什么

上一批（第二十五批）的 qbrowser.qe 只会做一件事：给一个 `https://` 地址，把页面抓回来、
剥标签、按 72 列排成纯文本。这一批补四件基础功能，都是"能真正浏览网页"绕不过去的东西：

1. **明文 http://** 走 80 端口，不验签，页脚明确标出来。
2. **跳转跟随** 最多 5 跳，Location 支持绝对地址、协议相对 `//host/x`、站内绝对 `/x`、相对 `x`。
3. **gzip / deflate 解压** 自己写的 RFC 1951 inflate，不借 zlib。
4. **长页分页** 一页 150 行，页脚印 `from=N` 看下一页。

## 二、内核侧改动

46 号系统调用原来只认 `https://`，cap 卡在 32768。这批放宽到两种 scheme、65536 字节。

```
case 46: /* https(url, buf, cap) / http(url, buf, cap) */
    cap 上限 32768 -> 65536
    scheme: https:// -> is_tls=1，http:// -> is_tls=0，其他 -> -1
    分流:  is_tls ? tls_https_get(...) : http_get(...)
```

`kernel/tcp.c` 的 `http_get()` 去掉 `static`，`kernel/k.h` 加原型，让 proc.c 能直接调它。
两侧请求头都加了 `Accept-Encoding: gzip`，否则服务器根本不会压，解压逻辑永远跑不到。

## 三、用户态：qinflat.c

`boot/usr/c/qinflat.c`，约 560 行，`#include` 进 qbrowser.c 的同一个编译单元（QK 的 .qe 是
crt0 + libc + 单 .o 链接，多一个 .o 就得改 Makefile，这不值得）。

- `bits_get` / `huff_build` / `huff_decode`：canonical Huffman，puff 风格。
- `inflate_block`：stored / fixed / dynamic 三种块，含 16、17、18 三种码长重复码。
- `inflate_raw`：逐块直到 final。
- `crc32_of` + `qb_gunzip`：gzip 头 flags（FEXTRA / FNAME / FCOMMENT / FHCRC）都跳，
  尾部按 CRC32 与 ISIZE 校验；zlib 头用 `(b0<<8|b1)%31==0 && 低4位==8 && !(b1&0x20)` 认。
- `qb_url_join` / `url_split` / `str_copy`：给跳转用。

**缓冲满了不算坏数据。** 政府网首页解压出来 67775 字节，比 64 KiB 缓冲大。第一版直接返回
"解不开"，整页变成乱码。改成：写满时置 `g_inflate_full=1`、返回已经装进去的字节数、跳过
CRC 校验，浏览器照常显示前面 65535 字节，并在状态行注明"页面超过 64 KiB，只装了前面这一段"。
真实浏览器是边解边画、不需要整页驻留；QK 这一版还没到那一步，先用截断顶上。

## 四、qbrowser.c 改动

- `PAGE_MAX` 16384 -> 65536，加 `plain[PAGE_MAX]` 承接解压结果。
- 新增 `hdr_get()`：原来只有 `hdr_tok()` 能判"有没有这个字段"，取不到 `Location`
  和 `Content-Encoding` 的值。
- `flush_line()` 改成分页计数：`g_skip` / `g_seen` / `g_show` / `g_more`，`PAGE_LINES 150`。
- `main()` 重写：地址可以是 `http://` 或 `https://`，第二个参数可以是 `from=N`；
  跳转链最多 5 跳；正文先解 chunked，再按 `Content-Encoding` 解 gzip/deflate；
  页脚按 scheme 分两句话——证书链验签通过，或者"明文连接：内容在链路上没有任何保护"。

## 五、判据

**gzip**（`https://example.org/`，746 字节响应）

```
  HTTP 200    746 字节   正文 401 字节·gzip 已解开 577 字节
  标题  Example Domain
  纯文本渲染 · 标签与脚本已剥离 · 折行 72 列
  共 5 行，一页显示完
  证书链已通过验签，页面内容未被篡改
```

**明文 http**（`http://example.com/`）

```
  HTTP 200    714 字节   正文 401 字节·gzip 已解开 577 字节
  明文连接：内容在链路上没有任何保护，可能被人改过
```

**跳转 + 大页解压**（`https://www.ruanyifeng.com/blog/`）

```
  地址  https://www.ruanyifeng.com/blog/
  跳转 302 → https://www.ruanyifeng.com/blog/index.html
  HTTP 200    9002 字节   正文 8309 字节·gzip 已解开 20615 字节
  标题  阮一峰的网络日志
```

**截断提示**（`https://www.gov.cn/`，解压后 67775 字节）

```
  HTTP 200    15409 字节   正文 14881 字节·gzip 已解开 65535 字节（页面超过 64 KiB，只装了前面这一段）
  标题  中国政府网_中央人民政府门户网站
```

**分页**（`https://www.w3.org/Protocols/rfc2616/rfc2616.txt`，817 行）

```
  共 817 行，本页显示第 1~150 行；用 from=150 看下一页（还有 667 行）

（加 from=150 后）
  共 817 行，本页显示第 151~300 行；用 from=300 看下一页（还有 517 行）
```

## 六、主机端单测

`tools/test_qbrowser.c` 扩了两组用例，`gcc -Wall -Wextra` 零告警：

- URL 拼接 6 例：站内绝对、相对、协议相对、跨 scheme 绝对、裸域名补斜杠、`../` 原样拼。
  协议相对那一例第一版是错的——`https://example.com` 直接接 `cdn.example.com/z`，
  少了 `//`。修法是把"不带斜杠的 proto"和"带 // 的 head"分开存。
- 解压 4 例：gzip 动态哈夫曼、gzip 存块（level 0）、zlib deflate、截断（cap=1023 必须
  返回 1023 而不是报错）。四种全部通过。

## 七、这批没做的

- 图形排版（CSS 盒模型、块级/行内、图片）：仍是纯文本。
- 地址栏输入：QK 的应用窗口还没有键盘和鼠标事件通道，只能在启动参数里给地址。
- 交互式翻页（PgUp/PgDn 或滚轮）：同上，缺输入，只能 `from=N`。
- 多标签、书签、历史、Cookie：都没有。
- 证书有效期检查：`kernel/rtc.c` 有 CMOS 实时钟，还没接进 x509。
- `netd.qe` 下沉：网络栈仍在内核 ring0。
