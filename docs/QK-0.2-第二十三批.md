# QK 0.2 (Basis) 第二十三批：TLS 1.3 与第一页 HTTPS

日期：2026-12-22

## 一、这批的判据

```
[crypto] selftest pass (sha256/hmac/aes128/gcm/x25519)
[tls] handshake done (cert NOT verified)
[https] example.com 888 bytes, status: HTTP/1.1 200 OK
[tls] handshake done (cert NOT verified)
[https] www.baidu.com 1533 bytes, status: HTTP/1.0 200 OK
```

两个站点、两条完整 TLS 1.3 握手，全部由 QK 自己算：自己的 x25519、自己的
HKDF 密钥调度、自己的 AES-128-GCM 记录加解密、自己验的服务器 Finished。

## 二、分两层写

### `kernel/crypto.c`：密码学底座（约 700 行）

只做 TLS 1.3 的最小集合，不接受"顺便实现一下"的扩张：

- SHA-256，流式（init/update/final），供 transcript 累积用。
- HMAC-SHA256。
- HKDF-Extract / HKDF-Expand-Label（`tls13 ` 前缀、长度前缀 label 与 context）。
- AES-128：字节级 SBOX / ShiftRows / MixColumns，教学可读优先于查表性能。
- GCM：GHASH（反射位序的 `gf_mul`）+ CTR；`gcm_encrypt` 输出 ct||tag，
  `gcm_decrypt` 输入同形并做常量时间比较。
- X25519：TweetNaCl 风格 16 肢 radix 2^16 阶梯运算。
- 随机数：CPUID 查 RDRAND，没有就 TSC 混合（QEMU 有 RDRAND，走前者）。

自检五组标准向量，开机就跑，`kmain` 在 `net_init()` 之前调用：

- SHA256("abc")
- HMAC RFC 4231 case 1
- AES-128 FIPS-197
- GCM NIST case 3（加密后解密回环）
- X25519 RFC 7748 §6.1

### `kernel/tls.c`：TLS 1.3 客户端（约 500 行）

范围故意收得很窄，写清楚比写多重要：

- 只谈 TLS 1.3，没有 TLS 1.2 回退。
- 只有 `TLS_AES_128_GCM_SHA256`（0x1301）+ x25519 一套。ChaCha20、P-256、
  RSA 密钥交换一律不广告，服务器不选这套就握手失败。
- 记录层：CCS 在 TLS 1.3 里只是给中间盒看的，读到直接丢；升级后的记录外层类型
  一律是 23，内层真类型在明文最后一位；nonce = IV XOR 序号（后 8 字节大端）。
- 握手：ClientHello（SNI + supported_groups + signature_algorithms +
  supported_versions + key_share + ALPN http/1.1）→ ServerHello → 用
  CH..SH 的 transcript hash 派生 `c hs traffic` / `s hs traffic` → 收
  EncryptedExtensions / Certificate / CertificateVerify / Finished →
  用 `finished` 标签的 HMAC 验服务器 Finished → 派生 master 与
  `c ap traffic` / `s ap traffic` → 发 CCS + 客户端 Finished → 换应用密钥。
- 大缓冲全部静态（`g_tls` 约 96 KiB），内核任务栈只有 16 KiB，栈上放不下一条记录。

## 三、踩到的坑：HKDF-Expand 写成了裸 SHA-256

第一版握手卡在 `record auth FAIL (len 1221)`，服务器第一个加密记录的 GCM 标签就是不过。

插桩打出两把密钥，`c_hs_key` 与 `s_hs_key` **一模一样**——两个不同 label 派生出同一把
密钥，只可能是 label 根本没进哈希。翻到 `hkdf_expand_label` 的块循环：

```c
sha256_init(&s);
sha256_update(&s, info, n);
sha256_update(&s, &counter, 1);
sha256_final(&s, t);
```

是裸 SHA-256，`secret`（PRK）从头到尾没参与。HKDF-Expand 的定义是
`T(i) = HMAC(PRK, T(i-1) || info || i)`，改成 `hmac_sha256(secret, 32, msg, m, t)`
之后一次通过。

顺带一提，这也是为什么自检五组向量全过却仍然错：五组向量里没有一组覆盖
HKDF-Expand-Label（RFC 8448 的握手向量才有），自检的盲区就在这。现在也没补，
但握手本身成了这件事的活证据。

## 四、必须明写的限制

**不做证书验证。** 加密是真的，中间人防护是假的。日志里每一行都写着
`handshake done (cert NOT verified)`，不允许在任何文档、任何界面里把它说成"安全"。
要可信，得先补 ECDSA P-256 与 RSA-2048 验签（大数运算 + 证书链解析），
这是下一批之后的事。

其它没做：TLS 1.2、会话恢复（PSK / ticket）、0-RTT、ChaCha20、证书链解析、
OCSP、SNI 之外的任何扩展协商。

## 五、下一步

1. `qbrowser.qe` 第一版：在 `tls_https_get()` 上接纯文本渲染，先把
   `https://example.com` 显示到 1280×800 的画布上。
2. HTML 简化排版：标题、段落、链接、列表，够读新闻就行。
3. 证书验签（ECDSA P-256 先行），把 `cert NOT verified` 这行字去掉。
