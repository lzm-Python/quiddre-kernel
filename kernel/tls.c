#include "k.h"
#include "io.h"

/* 第二十三批：TLS 1.3 客户端（只做客户端，只支持 TLS_AES_128_GCM_SHA256）。
 *
 * 明写三件事：
 * 1. 只谈 TLS 1.3。没有 TLS 1.2 回退——今天主流的站点都支持 1.3，回退等真碰到再说。
 * 2. 只支持 x25519 + AES-128-GCM + SHA-256 这一套。侍候不了 RSA 密钥交换，也不需要。
 * 3. **不做证书验证**。加密是真的，中间人防护是假的。日志里会明写这一点，
 *    不许在任何地方说它"安全"。等把 ECDSA/RSA 验签和大数补齐，再谈可信。
 */

#define TLS_HS 22
#define TLS_CCS 20
#define TLS_ALERT 21
#define TLS_APP 23

#define TLS_BUF 20480
#define TLS_HSBUF 40960
#define TLS_RECMAX 18432

struct tls {
    int conn;
    int state; /* 0 明文握手中 / 1 握手密钥 / 2 应用密钥 */
    uint8_t cpriv[32], cpub[32];
    uint8_t crandom[32], srandom[32];
    uint8_t hs_secret[32];
    uint8_t c_hs_key[16], c_hs_iv[12];
    uint8_t s_hs_key[16], s_hs_iv[12];
    uint8_t c_ap_key[16], c_ap_iv[12];
    uint8_t s_ap_key[16], s_ap_iv[12];
    struct sha256 th;
    uint64_t wseq, rseq;
    uint8_t raw[TLS_BUF];
    int rawlen;
    uint8_t hsb[TLS_HSBUF];
    int hslen;
    uint8_t rec[TLS_RECMAX];
};

static struct tls g_tls;

/* 服务器证书链（DER 原样存，最长 6 张、共 24 KiB） */
static uint8_t g_chain_pool[24576];
static int g_chain_pool_used;
static const uint8_t *g_chain_der[6];
static int g_chain_len[6];
static int g_chain_n;
static struct x509_key g_leaf_key;
static int g_leaf_key_ok;
static char g_chain_why[128];
static char g_chain_cn[96];

static void mc(void *d, const void *s, int n) {
    uint8_t *a = (uint8_t *)d;
    const uint8_t *b = (const uint8_t *)s;
    for (int i = 0; i < n; i++) {
        a[i] = b[i];
    }
}

static void ms(void *d, int c, int n) {
    uint8_t *a = (uint8_t *)d;
    for (int i = 0; i < n; i++) {
        a[i] = (uint8_t)c;
    }
}

static uint16_t rd16(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }
static int rd24(const uint8_t *p) { return (p[0] << 16) | (p[1] << 8) | p[2]; }
static void wr16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}
static void wr24(uint8_t *p, int v) {
    p[0] = (uint8_t)(v >> 16);
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)v;
}

/* ---------- 记录层 ---------- */
static int fill_raw(struct tls *t, int need, uint32_t timeout_ms) {
    while (t->rawlen < need) {
        int got = tcp_recv(t->conn, t->raw + t->rawlen, TLS_BUF - t->rawlen, timeout_ms);
        if (got <= 0) {
            return 0;
        }
        t->rawlen += got;
    }
    return 1;
}

static void make_nonce(uint8_t out[12], const uint8_t iv[12], uint64_t seq) {
    mc(out, iv, 12);
    for (int i = 0; i < 8; i++) {
        out[11 - i] ^= (uint8_t)(seq >> (i * 8));
    }
}

static int write_record(struct tls *t, uint8_t type, const uint8_t *data, int len) {
    static uint8_t pkt[TLS_RECMAX + 64];
    static uint8_t body[TLS_RECMAX + 1];
    if (t->state == 0 || type == TLS_CCS) {
        if (len + 5 > (int)sizeof(pkt)) {
            return -1;
        }
        pkt[0] = type;
        pkt[1] = 0x03;
        pkt[2] = 0x03;
        wr16(pkt + 3, (uint16_t)len);
        mc(pkt + 5, data, len);
        return tcp_send(t->conn, pkt, len + 5) == len + 5 ? 0 : -1;
    }
    int inner = len + 1;
    if (inner + 16 + 5 > (int)sizeof(pkt)) {
        return -1;
    }
    pkt[0] = TLS_APP;
    pkt[1] = 0x03;
    pkt[2] = 0x03;
    wr16(pkt + 3, (uint16_t)(inner + 16));
    uint8_t nonce[12];
    make_nonce(nonce, t->state == 1 ? t->c_hs_iv : t->c_ap_iv, t->wseq);
    const uint8_t *key = t->state == 1 ? t->c_hs_key : t->c_ap_key;
    mc(body, data, len);
    body[len] = type;
    gcm_encrypt(key, nonce, pkt, 5, body, inner, pkt + 5);
    t->wseq++;
    int total = 5 + inner + 16;
    return tcp_send(t->conn, pkt, total) == total ? 0 : -1;
}

/* 读一条记录，返回明文与内部类型；CCS 在这里被吞掉 */
static int read_record(struct tls *t, uint8_t *type, uint8_t *out, int *outlen, uint32_t timeout_ms) {
    for (;;) {
        if (!fill_raw(t, 5, timeout_ms)) {
            return 0;
        }
        int len = rd16(t->raw + 3);
        if (len <= 0 || len > TLS_RECMAX) {
            kprintf("[tls] bad record len %d\n", len);
            return 0;
        }
        if (!fill_raw(t, 5 + len, timeout_ms)) {
            return 0;
        }
        uint8_t rt = t->raw[0];
        if (rt == TLS_CCS) { /* 兼容用的 ChangeCipherSpec，按 RFC 直接忽略 */
            for (int i = 5 + len; i < t->rawlen; i++) {
                t->raw[i - (5 + len)] = t->raw[i];
            }
            t->rawlen -= 5 + len;
            continue;
        }
        if (t->state == 0) {
            mc(out, t->raw + 5, len);
            *outlen = len;
            *type = rt;
        } else {
            uint8_t nonce[12];
            make_nonce(nonce, t->state == 1 ? t->s_hs_iv : t->s_ap_iv, t->rseq);
            const uint8_t *key = t->state == 1 ? t->s_hs_key : t->s_ap_key;
            if (len < 17) {
                return 0;
            }
            if (!gcm_decrypt(key, nonce, t->raw, 5, t->raw + 5, len - 16, out)) {
                kprintf("[tls] record auth FAIL (len %d)\n", len);
                return 0;
            }
            t->rseq++;
            int plen = len - 16;
            if (plen < 1) {
                return 0;
            }
            *type = out[plen - 1]; /* 内层类型 */
            *outlen = plen - 1;
        }
        for (int i = 5 + len; i < t->rawlen; i++) {
            t->raw[i - (5 + len)] = t->raw[i];
        }
        t->rawlen -= 5 + len;
        return 1;
    }
}

/* ---------- 握手消息 ---------- */
static void th_begin(struct tls *t) { sha256_init(&t->th); }

static void th_add(struct tls *t, const void *p, int n) { sha256_update(&t->th, p, n); }

static void th_hash(struct tls *t, uint8_t out[32]) {
    struct sha256 tmp = t->th;
    sha256_final(&tmp, out);
}

static int hs_next(struct tls *t, uint8_t *type, uint8_t **body, int *blen, uint32_t timeout_ms) {
    for (;;) {
        if (t->hslen >= 4) {
            int ml = rd24(t->hsb + 1);
            if (ml < 0 || ml > TLS_HSBUF - 4) {
                return 0;
            }
            if (t->hslen >= 4 + ml) {
                *type = t->hsb[0];
                *body = t->hsb + 4;
                *blen = ml;
                return 1;
            }
        }
        uint8_t rt;
        uint8_t *tmp = t->rec;
        int rl;
        if (!read_record(t, &rt, tmp, &rl, timeout_ms)) {
            return 0;
        }
        if (rt == TLS_ALERT) {
            kprintf("[tls] alert %d %d\n", rl >= 1 ? tmp[0] : -1, rl >= 2 ? tmp[1] : -1);
            return 0;
        }
        if (rt != TLS_HS) {
            continue;
        }
        if (t->hslen + rl > TLS_HSBUF) {
            kprintf("[tls] handshake buffer overflow\n");
            return 0;
        }
        mc(t->hsb + t->hslen, tmp, rl);
        t->hslen += rl;
    }
}

/* 消费一条已处理的握手消息：先入 transcript，再从缓冲里挪走 */
static void hs_done(struct tls *t, uint8_t *body, int blen) {
    uint8_t *msg = body - 4;
    int total = 4 + blen;
    th_add(t, msg, total);
    for (int i = total; i < t->hslen; i++) {
        t->hsb[i - total] = t->hsb[i];
    }
    t->hslen -= total;
}

/* ---------- ClientHello ---------- */
struct wr {
    uint8_t *p;
    int n;
};

static void w8(struct wr *w, int v) { w->p[w->n++] = (uint8_t)v; }
static void w16(struct wr *w, int v) { w->p[w->n++] = (uint8_t)(v >> 8); w->p[w->n++] = (uint8_t)v; }
static void w24(struct wr *w, int v) {
    w->p[w->n++] = (uint8_t)(v >> 16);
    w->p[w->n++] = (uint8_t)(v >> 8);
    w->p[w->n++] = (uint8_t)v;
}
static void wb(struct wr *w, const void *s, int n) {
    mc(w->p + w->n, s, n);
    w->n += n;
}

static int build_client_hello(struct tls *t, const char *host, uint8_t *out, int cap) {
    struct wr w = {out, 0};
    uint8_t sid[32];
    crypto_random(t->crandom, 32);
    crypto_random(sid, 32);
    crypto_random(t->cpriv, 32);
    uint8_t base[32];
    ms(base, 0, 32);
    base[0] = 9;
    x25519(t->cpub, t->cpriv, base);

    w8(&w, TLS_HS);
    w16(&w, 0x0301); /* 记录层版本，兼容老中间盒 */
    w16(&w, 0);      /* 长度回填 */
    int hs = w.n;
    w8(&w, 1); /* client_hello */
    w24(&w, 0);
    w16(&w, 0x0303);
    wb(&w, t->crandom, 32);
    w8(&w, 32); /* session_id：31..32 字节会触发兼容模式 */
    wb(&w, sid, 32);
    w16(&w, 2); /* 只报一套 */
    w16(&w, 0x1301); /* TLS_AES_128_GCM_SHA256 */
    w8(&w, 1);       /* 压缩方法：null */
    w8(&w, 0);

    int ext = w.n;
    w16(&w, 0); /* 扩展总长回填 */

    /* server_name */
    int sn = w.n;
    w16(&w, 0);
    w16(&w, 0);
    int hl = 0;
    while (host[hl]) {
        hl++;
    }
    w16(&w, hl + 3);
    w8(&w, 0);
    w16(&w, hl);
    wb(&w, host, hl);
    int sn_end = w.n;
    w.p[sn + 2] = (uint8_t)((sn_end - sn - 4) >> 8);
    w.p[sn + 3] = (uint8_t)(sn_end - sn - 4);

    /* supported_groups: x25519 */
    w16(&w, 10);
    w16(&w, 4);
    w16(&w, 2);
    w16(&w, 0x001D);

    /* signature_algorithms */
    w16(&w, 13);
    w16(&w, 8);
    w16(&w, 6);
    w16(&w, 0x0403); /* ecdsa_secp256r1_sha256 */
    w16(&w, 0x0503); /* ecdsa_secp384r1_sha384 */
    w16(&w, 0x0401); /* rsa_pkcs1_sha256 */

    /* supported_versions: TLS 1.3 */
    w16(&w, 43);
    w16(&w, 3);
    w8(&w, 2);
    w16(&w, 0x0304);

    /* key_share: 一个 x25519 */
    w16(&w, 51);
    w16(&w, 38);
    w16(&w, 36);
    w16(&w, 0x001D);
    w16(&w, 32);
    wb(&w, t->cpub, 32);

    /* ALPN: http/1.1 */
    w16(&w, 16);
    w16(&w, 11);
    w16(&w, 9);
    w8(&w, 8);
    wb(&w, "http/1.1", 8);

    int end = w.n;
    wr16(w.p + ext, (uint16_t)(end - ext - 2));
    wr24(w.p + hs + 1, end - hs - 4);
    wr16(w.p + 3, (uint16_t)(end - 5));
    if (end > cap) {
        return -1;
    }
    return end;
}

/* ---------- Certificate / CertificateVerify ---------- */
static void chain_reset(void) {
    g_chain_pool_used = 0;
    g_chain_n = 0;
    g_leaf_key_ok = 0;
    g_chain_why[0] = 0;
    g_chain_cn[0] = 0;
}

/* Certificate: context<1> + list<3>，每项 cert_data<3> + extensions<2> */
static int parse_cert_message(const uint8_t *b, int n) {
    chain_reset();
    if (n < 4) {
        return 0;
    }
    int i = 0;
    int ctx = b[i++];
    i += ctx;
    if (i + 3 > n) {
        return 0;
    }
    int list = (b[i] << 16) | (b[i + 1] << 8) | b[i + 2];
    i += 3;
    int end = i + list;
    if (end > n) {
        end = n;
    }
    while (i + 3 <= end && g_chain_n < 6) {
        int clen = (b[i] << 16) | (b[i + 1] << 8) | b[i + 2];
        i += 3;
        if (clen <= 0 || i + clen > end) {
            return 0;
        }
        if (g_chain_pool_used + clen > (int)sizeof(g_chain_pool)) {
            return 0;
        }
        mc(g_chain_pool + g_chain_pool_used, b + i, clen);
        g_chain_der[g_chain_n] = g_chain_pool + g_chain_pool_used;
        g_chain_len[g_chain_n] = clen;
        g_chain_pool_used += clen;
        g_chain_n++;
        i += clen;
        if (i + 2 > end) {
            break;
        }
        int el = (b[i] << 8) | b[i + 1];
        i += 2 + el;
    }
    if (!g_chain_n) {
        return 0;
    }
    g_leaf_key_ok = x509_leaf_key(g_chain_der[0], g_chain_len[0], &g_leaf_key);
    kprintf("[tls] certificate chain: %d cert(s), leaf key %s\n", g_chain_n,
            g_leaf_key_ok ? (g_leaf_key.kind == 1 ? "ECDSA" : "RSA") : "unparsed");
    return g_leaf_key_ok;
}

/* CertificateVerify: 签名覆盖 "64 个空格 + 上下文串 + 0 + transcript hash" */
static int verify_cert_verify(struct tls *t, const uint8_t *b, int n) {
    if (n < 4 || !g_leaf_key_ok) {
        return 0;
    }
    int scheme = (b[0] << 8) | b[1];
    int slen = (b[2] << 8) | b[3];
    if (n < 4 + slen) {
        return 0;
    }
    int alg;
    switch (scheme) {
    case 0x0403:
        alg = 1;
        break;
    case 0x0503:
        alg = 2;
        break;
    case 0x0401:
        alg = 3;
        break;
    case 0x0501:
        alg = 4;
        break;
    case 0x0601:
        alg = 5;
        break;
    default:
        kprintf("[tls] unsupported CertificateVerify scheme %04x\n", scheme);
        return 0;
    }
    static uint8_t content[64 + 33 + 1 + 32];
    int k = 0;
    for (int i = 0; i < 64; i++) {
        content[k++] = ' ';
    }
    const char *ctxs = "TLS 1.3, server CertificateVerify";
    for (int i = 0; ctxs[i]; i++) {
        content[k++] = (uint8_t)ctxs[i];
    }
    content[k++] = 0;
    uint8_t th[32];
    th_hash(t, th);
    mc(content + k, th, 32);
    k += 32;
    if (!x509_sig_check(&g_leaf_key, alg, content, k, b + 4, slen)) {
        return 0;
    }
    return 1;
}

/* ---------- ServerHello ---------- */
static int parse_server_hello(struct tls *t, uint8_t *b, int n, uint8_t server_pub[32]) {
    if (n < 38) {
        return 0;
    }
    mc(t->srandom, b + 2, 32);
    int i = 34;
    int sidlen = b[i++];
    i += sidlen;
    if (i + 3 > n) {
        return 0;
    }
    uint16_t suite = rd16(b + i);
    i += 2;
    i += 1; /* compression */
    if (suite != 0x1301) {
        kprintf("[tls] server picked suite %x, we only do 1301\n", suite);
        return 0;
    }
    if (i + 2 > n) {
        return 0;
    }
    int extlen = rd16(b + i);
    i += 2;
    int end = i + extlen;
    if (end > n) {
        end = n;
    }
    int got_key = 0;
    while (i + 4 <= end) {
        int et = rd16(b + i);
        int el = rd16(b + i + 2);
        i += 4;
        if (i + el > end) {
            break;
        }
        if (et == 51 && el >= 36 && rd16(b + i) == 0x001D) {
            mc(server_pub, b + i + 4, 32);
            got_key = 1;
        } else if (et == 43 && el >= 2) {
            if (rd16(b + i) != 0x0304) {
                kprintf("[tls] server is not TLS1.3\n");
                return 0;
            }
        }
        i += el;
    }
    return got_key;
}

/* ---------- 密钥派生 ---------- */
static void derive_secret(const uint8_t secret[32], const char *label, const uint8_t *ctx, int clen,
                          uint8_t out[32]) {
    hkdf_expand_label(secret, label, ctx, clen, out, 32);
}

static void expand_key_iv(const uint8_t secret[32], uint8_t key[16], uint8_t iv[12]) {
    hkdf_expand_label(secret, "key", 0, 0, key, 16);
    hkdf_expand_label(secret, "iv", 0, 0, iv, 12);
}

/* ---------- 握手主流程 ---------- */
static int do_handshake(struct tls *t, const char *host) {
    static uint8_t ch[TLS_RECMAX];
    uint8_t empty_hash[32];
    sha256("", 0, empty_hash);

    th_begin(t);
    int chlen = build_client_hello(t, host, ch, sizeof(ch));
    if (chlen < 0) {
        return 0;
    }
    th_add(t, ch + 5, chlen - 5); /* transcript 只算握手消息本身 */
    if (tcp_send(t->conn, ch, chlen) != chlen) {
        kprintf("[tls] clienthello send failed\n");
        return 0;
    }
    kprintf("[tls] clienthello %d bytes\n", chlen);

    uint8_t type, *body;
    int blen;
    if (!hs_next(t, &type, &body, &blen, 5000) || type != 2) {
        kprintf("[tls] no serverhello (type %d)\n", type);
        return 0;
    }
    uint8_t server_pub[32];
    if (!parse_server_hello(t, body, blen, server_pub)) {
        kprintf("[tls] serverhello unusable\n");
        return 0;
    }
    hs_done(t, body, blen);
    kprintf("[tls] serverhello ok, suite 1301\n");

    uint8_t shared[32];
    x25519(shared, t->cpriv, server_pub);

    uint8_t zeros[32], early[32], derived[32], th[32];
    ms(zeros, 0, 32);
    hkdf_extract(0, 0, zeros, 32, early);
    th_hash(t, th);
    derive_secret(early, "derived", empty_hash, 32, derived);
    uint8_t hs_secret[32];
    hkdf_extract(derived, 32, shared, 32, hs_secret);

    uint8_t c_hs[32], s_hs[32];
    derive_secret(hs_secret, "c hs traffic", th, 32, c_hs);
    derive_secret(hs_secret, "s hs traffic", th, 32, s_hs);
    expand_key_iv(c_hs, t->c_hs_key, t->c_hs_iv);
    expand_key_iv(s_hs, t->s_hs_key, t->s_hs_iv);
    t->state = 1;
    /* 明文握手的中间几位：EncryptedExtensions / Certificate / CertificateVerify / Finished */
    int seen_ee = 0, seen_cert = 0, seen_cv = 0, seen_fin = 0;
    for (;;) {
        if (!hs_next(t, &type, &body, &blen, 8000)) {
            kprintf("[tls] handshake stalled (cert=%d cv=%d fin=%d)\n", seen_cert, seen_cv, seen_fin);
            return 0;
        }
        if (type == 11) {
            if (!parse_cert_message(body, blen)) {
                kprintf("[tls] certificate message unusable\n");
                return 0;
            }
            seen_cert = 1;
            hs_done(t, body, blen);
            continue;
        }
        if (type == 15) {
            if (!verify_cert_verify(t, body, blen)) {
                kprintf("[tls] CertificateVerify FAILED\n");
                return 0;
            }
            kprintf("[tls] CertificateVerify ok (leaf key proves possession)\n");
            seen_cv = 1;
            hs_done(t, body, blen);
            continue;
        }
        if (type == 8) {
            seen_ee = 1;
            hs_done(t, body, blen);
            continue;
        }
        if (type == 20) {
            /* 服务器 Finished：先验，再入 transcript */
            uint8_t fk[32], th2[32];
            th_hash(t, th2);
            hkdf_expand_label(s_hs, "finished", 0, 0, fk, 32);
            uint8_t want[32];
            hmac_sha256(fk, 32, th2, 32, want);
            int ok = 1;
            for (int i = 0; i < 32; i++) {
                if (i >= blen || want[i] != body[i]) {
                    ok = 0;
                }
            }
            if (!ok) {
                kprintf("[tls] server finished MISMATCH\n");
                return 0;
            }
            hs_done(t, body, blen);
            seen_fin = 1;
            kprintf("[tls] server finished verified\n");
            break;
        }
        /* 其它消息一律吃进 transcript 往前走 */
        hs_done(t, body, blen);
    }
    if (!seen_ee || !seen_cert || !seen_cv || !seen_fin) {
        kprintf("[tls] incomplete server flight (ee=%d cert=%d cv=%d fin=%d)\n", seen_ee, seen_cert,
                seen_cv, seen_fin);
        return 0;
    }

    /* 证书链：拼链、逐级验签、查内置根、比域名 */
    if (g_chain_n == 0) {
        kprintf("[tls] no certificate received\n");
        return 0;
    }
    int trusted = x509_verify(g_chain_der, g_chain_len, g_chain_n, host, g_chain_why,
                              sizeof(g_chain_why), g_chain_cn, sizeof(g_chain_cn));
    kprintf("[tls] chain %s: %s (CN=%s)\n", trusted ? "TRUSTED" : "REJECTED", g_chain_why, g_chain_cn);
    if (!trusted) {
        return 0;
    }

    /* 应用密钥 */
    uint8_t master[32], derived2[32], c_ap[32], s_ap[32];
    th_hash(t, th);
    derive_secret(hs_secret, "derived", empty_hash, 32, derived2);
    hkdf_extract(derived2, 32, zeros, 32, master);
    derive_secret(master, "c ap traffic", th, 32, c_ap);
    derive_secret(master, "s ap traffic", th, 32, s_ap);
    expand_key_iv(c_ap, t->c_ap_key, t->c_ap_iv);
    expand_key_iv(s_ap, t->s_ap_key, t->s_ap_iv);

    /* 客户端 Finished：CCS 给中间盒看，Finished 用握手密钥 */
    uint8_t ccs = 1;
    write_record(t, TLS_CCS, &ccs, 1);
    uint8_t ck[32], th3[32];
    hkdf_expand_label(c_hs, "finished", 0, 0, ck, 32);
    th_hash(t, th3);
    uint8_t verify[32];
    hmac_sha256(ck, 32, th3, 32, verify);
    uint8_t fin[4 + 32];
    fin[0] = 20;
    wr24(fin + 1, 32);
    mc(fin + 4, verify, 32);
    if (write_record(t, TLS_HS, fin, 36) < 0) {
        kprintf("[tls] client finished send failed\n");
        return 0;
    }
    t->wseq = 0;
    t->rseq = 0;
    t->state = 2;
    kprintf("[tls] handshake done, server authentication ok\n");
    return 1;
}

/* ---------- 对外：https 取一页 ---------- */
static int tls_https_get_locked(const char *host, const char *path, char *out, int cap) {
    struct tls *t = &g_tls;
    ms(t, 0, sizeof(*t));
    uint8_t ip[4];
    if (!net_resolve(host, ip, 3000)) {
        kprintf("[tls] dns failed\n");
        return -1;
    }
    t->conn = tcp_connect(ip, 443, 5000);
    if (t->conn < 0) {
        kprintf("[tls] connect 443 failed\n");
        return -1;
    }
    if (!do_handshake(t, host)) {
        tcp_close(t->conn);
        return -1;
    }

    uint8_t req[512];
    int n = 0;
    const char *parts[7] = {"GET ", path, " HTTP/1.0\r\nHost: ", host,
                            "\r\nUser-Agent: qk/0.2\r\nAccept: */*\r\nAccept-Encoding: gzip\r\nConnection: close\r\n\r\n", 0, 0};
    for (int k = 0; k < 5; k++) {
        for (int i = 0; parts[k][i] && n < 500; i++) {
            req[n++] = (uint8_t)parts[k][i];
        }
    }
    if (write_record(t, TLS_APP, req, n) < 0) {
        kprintf("[tls] request send failed\n");
        tcp_close(t->conn);
        return -1;
    }

    int total = 0;
    for (;;) {
        uint8_t type;
        uint8_t *buf = t->rec;
        int bl;
        if (!read_record(t, &type, buf, &bl, 10000)) {
            kprintf("[tls] app read stopped (state=%d closed=%d got=%d)\n", tcp_state(t->conn),
                    tcp_peer_closed(t->conn), total);
            break;
        }
        if (type == TLS_ALERT) {
            kprintf("[tls] alert %d %d during data\n", bl >= 1 ? buf[0] : -1, bl >= 2 ? buf[1] : -1);
            break;
        }
        if (type != TLS_APP) {
            continue;
        }
        int take = bl;
        if (total + take > cap - 1) {
            take = cap - 1 - total;
        }
        mc(out + total, buf, take);
        total += take;
        if (total >= cap - 1) {
            break;
        }
    }
    out[total] = 0;
    tcp_close(t->conn);
    return total > 0 ? total : -1;
}

/* b42：TLS 客户端是单实例静态状态（一条连接、一份握手上下文、一条证书链），
 * ring3 的取页请求和 netd 的自检同时进来就会互相踩栈——b42 第一次跑就是
 * 两个 tls_https_get 撞在一起，握手后直接 GP。这里用一把粗锁串起来，
 * 同一时刻只允许一个取页在跑。 */
static volatile int g_fetch_lock;

int tls_https_get(const char *host, const char *path, char *out, int cap) {
    uint64_t t0 = timer_ticks();
    while (g_fetch_lock) {
        if ((int)(timer_ticks() - t0) >= 20000) {
            return -2; /* 等不到锁：宁可报错，也不要两条连接踩一块状态 */
        }
        sched_sleep(5);
    }
    g_fetch_lock = 1;
    int r = tls_https_get_locked(host, path, out, cap);
    g_fetch_lock = 0;
    return r;
}

static void https_probe(const char *host, const char *path) {
    static char page[16384];
    int n = tls_https_get(host, path, page, sizeof(page));
    if (n <= 0) {
        kprintf("[https] %s failed\n", host);
        return;
    }
    int eol = 0;
    while (eol < n && page[eol] != '\r' && page[eol] != '\n') {
        eol++;
    }
    kprintf("[https] %s %d bytes, status: ", host, n);
    for (int i = 0; i < eol && i < 40; i++) {
        kputc(page[i]);
    }
    kprintf("\n");
}

/* 反证：把链上叶子的签名区改一个字节，验证必须失败；改回来必须恢复。
 * 这一条比"验过了"更有说服力——它证明验签不是永远返回真。 */
static void chain_tamper_test(const char *host) {
    if (g_chain_n < 1 || g_chain_len[0] < 16) {
        return;
    }
    uint8_t *der = (uint8_t *)g_chain_der[0];
    int at = g_chain_len[0] - 8;
    uint8_t save = der[at];
    der[at] ^= 0x01;
    char why[128], cn[96];
    int bad = x509_verify(g_chain_der, g_chain_len, g_chain_n, host, why, sizeof(why), cn, sizeof(cn));
    der[at] = save;
    int good = x509_verify(g_chain_der, g_chain_len, g_chain_n, host, why, sizeof(why), cn, sizeof(cn));
    kprintf("[x509] tamper test: tampered=%s restored=%s\n", bad ? "ACCEPTED(bug)" : "rejected",
            good ? "trusted" : "still broken");
}

void tls_selftest(void) {
    if (!net_ready()) {
        return;
    }
    https_probe("example.com", "/");
    chain_tamper_test("example.com");
    https_probe("www.baidu.com", "/");
}
