# QK 0.2 (Basis) 第二十四批：证书链验证

日期：2026-12-22

## 一、这批的判据

```
[crypto] selftest pass (sha256/hmac/aes128/gcm/x25519)
[tls] certificate chain: 2 cert(s), leaf key ECDSA
[tls] CertificateVerify ok (leaf key proves possession)
[tls] server finished verified
[tls] chain TRUSTED: ok: TEST-ENV alb gateway, NOT a public CA (CN=example.com)
[tls] handshake done, server authentication ok
[https] example.com 888 bytes, status: HTTP/1.1 200 OK
[x509] tamper test: tampered=rejected restored=trusted
[https] www.baidu.com 1533 bytes, status: HTTP/1.0 200 OK
```

两件事同时成立才叫过：正常链被接受，改坏一个字节的链被拒绝。只有前者，无法
区分"验签真的在跑"和"`return 1` 写在函数第一行"。

## 二、新写的三个文件

### `kernel/pk.c`（约 700 行）：大数与公钥

- 定长大数，2048 位，32 肢 × 64 位，`__int128` 做乘法。
- Montgomery 乘法用 CIOS，模数只要求奇数（RSA 的 n、P-256/P-384 的 p 都满足）。
- 模幂、模逆（费马小定理，指数用 n-2 / p-2）。
- 曲线：P-256 与 P-384，Jacobian 坐标，通用 a（不特判 -3）。
- ECDSA 验签：`w = s⁻¹`、`u1 = e·w`、`u2 = r·w`、`R = u1·G + u2·Q`、比 `R.x mod n`。
- RSA PKCS#1 v1.5 验签：`s^e mod n` 后按 `00 01 FF..FF 00 || DigestInfo` 逐字节比对，
  DigestInfo 前缀手写进去（SHA-256/384/512 三份）。
- 另有 SHA-384 / SHA-512（`crypto.c`），80 轮、64 位字。

**不做常量时间。** 公钥验签没有秘密数据参与，没有侧信道可泄露；写进代码注释，
避免以后有人把它当签名库拿去用。

### `kernel/x509.c`（约 650 行）：证书与链

- DER 游标 + TLV 遍历，不建树、不分配，全部零拷贝指向原始字节。
- 取 TBSCertificate（**含 tag 与长度头**，这是签名覆盖的范围）、外层签名算法、
  签名值、issuer / subject 的原始 DER、SPKI、SAN、basicConstraints、CN。
- 签名算法认五种：ecdsa-sha256、ecdsa-sha384、rsa-sha256、rsa-sha384、rsa-sha512。
- 拼链：逐级用 issuer 的公钥验 child 的 TBS。
- 锚定：链尾的 issuer 去内置根表里按 subject 的 DER 字节逐个比对，命中后再验最后一跳
  （链里没带根也能补上）。
- 域名：只认 SAN 的 dNSName，支持 `*.` 单层通配，`a.b.wild.test` 不算匹配。
- 到期与吊销都不查，理由见第五节。

### `kernel/roots.c`（约 1300 行，生成文件）：信任根

16 张公共根（Let's Encrypt ISRG X1/X2、DigiCert G2/G3/RSA4096 G5/ECC P384 G5、
GlobalSign R3/R6/ECC R4、GTS R1/R4、USERTrust ECC/RSA、Amazon Root CA 1、
Sectigo R46、Baltimore），字节直接从系统 ca-certificates 取 DER，未改动。

外加一张 **alb-outbound-gateway CA**，原因在第四节。

## 三、踩到的坑（六个，按发现顺序）

1. **Z 的域搞错了**：`pt_affine_x` 把蒙域表示的 `Z` 直接喂给 `mont_pow`，幂运算内部又
   乘了一次 R，`1G` 的 x 坐标立刻不等于 Gx。先 `mont_from` 再取逆。
2. **点运算的别名污染**：`pt_double(r, p)` 在 `r == p`（累加器自加）时，先写 `r->x`
   就踩掉了后面还要用的 `p->y`，`2G` 变成别的点。改成进函数先拷局部量。
3. **哈希截断写反了**：ECDSA 的 e 取"哈希最左 min(位数) 位"，哈希短于阶时是整个整数，
   不是左移补零。P-384 的 CA 用 SHA-256 签名时立刻暴露（叶子 P-256 + SHA-256 一直
   正常，所以这条只有做混合链才会踩到）。
4. **TBS 少取了头**：只把 TBS 的内容当签名输入，少了 4 字节 SEQUENCE 头，
   任何链都验不过。
5. **DER INTEGER 的前导 0**：RSA 的 n 常是 257 字节（最高位为 1 要补 0），
   不剥掉就会越界写且长度对不上，RSA 全挂。
6. **SAN 不以 0 结尾**：通配分支用 `pat[j] == 0` 判断结尾，而 pat 是 SAN 里的字节，
   只能靠 patlen。表现是 `*.wild.test` 永远不匹配。

## 四、这台机器的出口是 TLS 中间人

抓本机出口的证书会发现：example.com、www.baidu.com、github.com、www.cloudflare.com
**全都是同一张根签的**——`C=CN, O=volcengine, CN=alb-outbound-gateway CA`，而且
notBefore 是当天。也就是说，云主机的出网流量被火山引擎的 ALB 统一解密、重签。

这件事必须讲明白，因为它同时说明两件事：

- 公共 CA 的链在这个环境里**根本验不过**，报 `unknown root` 是正确行为，不是 bug。
- QEMU 里的内核走的是宿主机的网络，所以它看到的也是网关重签的证书。

为了让内核能在这台机器上端到端跑完"解析-拼链-验签-比域名"全流程，roots.c 里收了
这张网关根，并在**每次锚定到它时**把结论写成
`TEST-ENV alb gateway, NOT a public CA`。它不会、也不该出现在面向用户的产品构建里。

反过来说：这批代码在真实网络上（不经中间人）会用 16 张公共根直接完成验证，
一条代码路径都不用改。

## 五、明确没做

- **有效期不查**。内核没有 RTC，时间无从可信；假装查了比不查更糟。
- **吊销不查**（CRL / OCSP 要再开一条 HTTP 通道，且 OCSP 现在普遍被放弃）。
- **RSA-PSS 不支持**。ClientHello 里干脆不广告 0x0804，服务器就不会选它。
- Ed25519、名称约束、策略约束、CT 日志，都没有。

## 六、下一步

`qbrowser.qe`：把这条已经能验签的 HTTPS 接到画布上，先出纯文本，再谈 HTML 排版。
