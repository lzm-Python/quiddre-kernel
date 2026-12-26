#include "k.h"

/* 第二十四批：X.509 证书链验证。
 *
 * 做的事：解析 DER、按 issuer/subject 拼链、逐级验签、查内置信任根、比对 SAN 域名。
 * 不做的事：有效期（内核没有 RTC，时间不可信，宁可不查也不能假装查了）、
 *           吊销（CRL/OCSP 要再开一条 HTTP 通道）、策略/名称约束的完整实现。
 * 所以这层的结论只说明"这张证书确实由某个受信任根签出来，且名字对得上"。
 */

/* ---------- DER 游标 ---------- */
struct dcur {
    const uint8_t *p;
    int n;
    int i;
};

static int d_next(struct dcur *d, int *tag, const uint8_t **val, int *len) {
    if (d->i + 2 > d->n) {
        return 0;
    }
    int t = d->p[d->i];
    int l = d->p[d->i + 1];
    int i = d->i + 2;
    if (l & 0x80) {
        int k = l & 0x7f;
        if (k < 1 || k > 3 || i + k > d->n) {
            return 0;
        }
        l = 0;
        for (int j = 0; j < k; j++) {
            l = (l << 8) | d->p[i++];
        }
    }
    if (l < 0 || i + l > d->n) {
        return 0;
    }
    *tag = t;
    *val = d->p + i;
    *len = l;
    d->i = i + l;
    return 1;
}

static void msg2(char *out, int cap, const char *a, const char *b) {
    int k = 0;
    for (int i = 0; a[i] && k < cap - 1; i++) {
        out[k++] = a[i];
    }
    for (int i = 0; b && b[i] && k < cap - 1; i++) {
        out[k++] = b[i];
    }
    out[k] = 0;
}

static void msg_depth(char *out, int cap, const char *a, int n) {
    int k = 0;
    for (int i = 0; a[i] && k < cap - 1; i++) {
        out[k++] = a[i];
    }
    char d[8];
    int m = 0;
    if (n == 0) {
        d[m++] = '0';
    }
    while (n > 0 && m < 7) {
        d[m++] = (char)('0' + n % 10);
        n /= 10;
    }
    while (m > 0 && k < cap - 1) {
        out[k++] = d[--m];
    }
    out[k] = 0;
}

static int oid_is(const uint8_t *v, int len, const char *hex) {
    int n = 0;
    while (hex[n] && hex[n + 1]) {
        n += 2;
    }
    if (len != n / 2) {
        return 0;
    }
    for (int i = 0; i < len; i++) {
        int hi, lo;
        char a = hex[i * 2], b = hex[i * 2 + 1];
        hi = a <= '9' ? a - '0' : (a | 0x20) - 'a' + 10;
        lo = b <= '9' ? b - '0' : (b | 0x20) - 'a' + 10;
        if (v[i] != (uint8_t)((hi << 4) | lo)) {
            return 0;
        }
    }
    return 1;
}

/* ---------- 证书 ---------- */
#define X509_MAX_CN 96

struct cert {
    const uint8_t *tbs;
    int tbs_len;
    const uint8_t *issuer;
    int issuer_len;
    const uint8_t *subject;
    int subject_len;
    int alg; /* 1 ecdsa-sha256, 2 ecdsa-sha384, 3 rsa-sha256, 4 rsa-sha384, 5 rsa-sha512 */
    int kind; /* 1 EC, 2 RSA */
    int curve;
    const uint8_t *ec_pub;
    int ec_pub_len;
    const uint8_t *rsa_n;
    int rsa_n_len;
    const uint8_t *rsa_e;
    int rsa_e_len;
    int64_t nb_key; /* 有效期起：YYYYMMDDHHMMSS 打包，0 表示没解出来 */
    int64_t na_key;
    const uint8_t *sig;
    int sig_len;
    const uint8_t *san;
    int san_len;
    int is_ca;
    char cn[X509_MAX_CN];
};

static int alg_from_oid(const uint8_t *v, int len) {
    if (oid_is(v, len, "2a8648ce3d040302")) {
        return 1;
    }
    if (oid_is(v, len, "2a8648ce3d040303")) {
        return 2;
    }
    if (oid_is(v, len, "2a864886f70d01010b")) {
        return 3;
    }
    if (oid_is(v, len, "2a864886f70d01010c")) {
        return 4;
    }
    if (oid_is(v, len, "2a864886f70d01010d")) {
        return 5;
    }
    return 0;
}

/* 从 Name 里抓 CN，纯给日志看 */
static void name_cn(const uint8_t *name, int len, char *out, int cap) {
    out[0] = 0;
    struct dcur d = {name, len, 0};
    int tag, l;
    const uint8_t *v;
    if (!d_next(&d, &tag, &v, &l) || tag != 0x30) {
        return;
    }
    struct dcur seq = {v, l, 0};
    while (seq.i < seq.n) {
        int t1, l1, t2, l2;
        const uint8_t *v1, *v2;
        if (!d_next(&seq, &t1, &v1, &l1) || t1 != 0x31) {
            return;
        }
        struct dcur set = {v1, l1, 0};
        if (!d_next(&set, &t2, &v2, &l2) || t2 != 0x30) {
            return;
        }
        struct dcur atv = {v2, l2, 0};
        int to, lo;
        const uint8_t *vo, *vv;
        if (!d_next(&atv, &to, &vo, &lo) || to != 0x06) {
            continue;
        }
        if (!oid_is(vo, lo, "550403")) {
            continue;
        }
        if (!d_next(&atv, &to, &vv, &lo)) {
            return;
        }
        int k = 0;
        for (int i = 0; i < lo && k < cap - 1; i++) {
            out[k++] = (char)vv[i];
        }
        out[k] = 0;
        return;
    }
}

static int parse_spki(struct cert *c, const uint8_t *v, int len) {
    struct dcur d = {v, len, 0};
    int tag, l;
    const uint8_t *alg, *bits;
    if (!d_next(&d, &tag, &alg, &l) || tag != 0x30) {
        return 0;
    }
    int alg_len = l;
    if (!d_next(&d, &tag, &bits, &l) || tag != 0x03) {
        return 0;
    }
    int bits_len = l;
    struct dcur a = {alg, alg_len, 0};
    int t2, l2;
    const uint8_t *oid;
    if (!d_next(&a, &t2, &oid, &l2) || t2 != 0x06) {
        return 0;
    }
    if (oid_is(oid, l2, "2a8648ce3d0201")) {
        c->kind = 1;
        if (!d_next(&a, &t2, &oid, &l2) || t2 != 0x06) {
            return 0;
        }
        if (oid_is(oid, l2, "2a8648ce3d030107")) {
            c->curve = CURVE_P256;
        } else if (oid_is(oid, l2, "2b81040022")) {
            c->curve = CURVE_P384;
        } else {
            return 0;
        }
        if (bits_len < 2 || bits[0] != 0) {
            return 0;
        }
        c->ec_pub = bits + 1;
        c->ec_pub_len = bits_len - 1;
        return 1;
    }
    if (oid_is(oid, l2, "2a864886f70d010101")) {
        c->kind = 2;
        if (bits_len < 3 || bits[0] != 0) {
            return 0;
        }
        struct dcur s = {bits + 1, bits_len - 1, 0};
        int t3, l3;
        const uint8_t *nv, *ev;
        if (!d_next(&s, &t3, &nv, &l3) || t3 != 0x30) {
            return 0;
        }
        struct dcur in = {nv, l3, 0};
        if (!d_next(&in, &t3, &nv, &l3) || t3 != 0x02) {
            return 0;
        }
        while (l3 > 1 && *nv == 0) { /* DER INTEGER 的前导 0 去掉 */
            nv++;
            l3--;
        }
        c->rsa_n = nv;
        c->rsa_n_len = l3;
        if (!d_next(&in, &t3, &ev, &l3) || t3 != 0x02) {
            return 0;
        }
        while (l3 > 1 && *ev == 0) {
            ev++;
            l3--;
        }
        c->rsa_e = ev;
        c->rsa_e_len = l3;
        return 1;
    }
    return 0;
}

static void parse_exts(struct cert *c, const uint8_t *v, int len) {
    struct dcur d = {v, len, 0};
    int tag, l;
    const uint8_t *seq;
    if (!d_next(&d, &tag, &seq, &l) || tag != 0x30) {
        return;
    }
    struct dcur s = {seq, l, 0};
    while (s.i < s.n) {
        int t1, l1, t2, l2, t3, l3;
        const uint8_t *v1, *oid, *val;
        if (!d_next(&s, &t1, &v1, &l1) || t1 != 0x30) {
            return;
        }
        struct dcur e = {v1, l1, 0};
        if (!d_next(&e, &t2, &oid, &l2) || t2 != 0x06) {
            return;
        }
        if (!d_next(&e, &t3, &val, &l3)) {
            return;
        }
        if (t3 == 0x01) { /* critical BOOLEAN，跳过再取下一个 */
            if (!d_next(&e, &t3, &val, &l3)) {
                return;
            }
        }
        if (t3 != 0x04) {
            continue;
        }
        if (oid_is(oid, l2, "551d11")) {
            c->san = val;
            c->san_len = l3;
        } else if (oid_is(oid, l2, "551d13")) {
            if (l3 >= 3 && val[0] == 0x30 && val[1] >= 1) {
                if (val[2] != 0x00) {
                    c->is_ca = 1;
                }
            }
        }
    }
}

/* 20260101000000 这种整数，方便直接比大小 */
static int64_t time_key(const uint8_t *p, int n) {
    if (n < 11) {
        return 0;
    }
    int year, off;
    if (p[0] == 0x18 || n >= 15) { /* GeneralizedTime: YYYYMMDDHHMMSSZ */
        if (n < 15) {
            return 0;
        }
        year = (p[0] - '0') * 1000 + (p[1] - '0') * 100 + (p[2] - '0') * 10 + (p[3] - '0');
        off = 4;
    } else { /* UTCTime: YYMMDDHHMMSSZ，50~99 算 19xx，其余 20xx */
        int yy = (p[0] - '0') * 10 + (p[1] - '0');
        year = (yy >= 50) ? 1900 + yy : 2000 + yy;
        off = 2;
    }
    int64_t key = (int64_t)year;
    for (int i = 0; i < 5; i++) {
        int d1 = p[off + i * 2], d2 = p[off + i * 2 + 1];
        if (d1 < '0' || d1 > '9' || d2 < '0' || d2 > '9') {
            return 0;
        }
        key = key * 100 + (d1 - '0') * 10 + (d2 - '0');
    }
    return key; /* YYYYMMDDHHMMSS */
}

/* 现在几点，按同样的打包法。RTC 读不出靠谱年份就返回 0（不判死刑） */
static int64_t now_key(void) {
    struct rtc_time t;
    if (!rtc_read(&t)) {
        return 0;
    }
    if (t.year < 2020 || t.year > 2100 || t.mon < 1 || t.mon > 12) {
        return 0;
    }
    return ((int64_t)t.year * 100 + t.mon) * 100000000LL + (int64_t)t.day * 1000000LL +
           (int64_t)t.hour * 10000LL + (int64_t)t.min * 100LL + t.sec;
}

/* 开机自检：两个日期串必须解成预期整数，回归时一眼能看见 */
void x509_time_selftest(void) {
    int64_t a = time_key((const uint8_t *)"260101000000Z", 13);
    int64_t b = time_key((const uint8_t *)"19990101000000Z", 15);
    kprintf("[x509] time parse selftest: utc=%u gen=%u %s\n",
            (unsigned)(a / 1000000LL), (unsigned)(b / 1000000LL),
            (a == 20260101000000LL && b == 19990101000000LL) ? "ok" : "FAIL");
}

static int cert_time_ok(const struct cert *c, int64_t now) {
    if (!now) {
        return 1; /* 时钟不可信时放行，交给上层决定 */
    }
    if (c->nb_key && now < c->nb_key) {
        return 0;
    }
    if (c->na_key && now > c->na_key) {
        return 0;
    }
    return 1;
}

static int cert_parse(const uint8_t *der, int len, struct cert *c) {
    for (int i = 0; i < (int)sizeof(*c); i++) {
        ((uint8_t *)c)[i] = 0;
    }
    struct dcur d = {der, len, 0};
    int tag, l;
    const uint8_t *seq;
    if (!d_next(&d, &tag, &seq, &l) || tag != 0x30) {
        return 0;
    }
    struct dcur top = {seq, l, 0};
    int t1, l1;
    const uint8_t *tbs, *alg, *sigbits;
    int tbs_start = top.i;
    if (!d_next(&top, &t1, &tbs, &l1) || t1 != 0x30) {
        return 0;
    }
    /* 签名算的是整个 TBSCertificate 的 DER，含 tag 与长度头 */
    c->tbs = seq + tbs_start;
    c->tbs_len = top.i - tbs_start;
    int tbs_len = l1;
    if (!d_next(&top, &t1, &alg, &l1) || t1 != 0x30) {
        return 0;
    }
    int alg_len = l1;
    if (!d_next(&top, &t1, &sigbits, &l1) || t1 != 0x03) {
        return 0;
    }
    if (l1 < 2 || sigbits[0] != 0) {
        return 0;
    }
    c->sig = sigbits + 1;
    c->sig_len = l1 - 1;

    /* 外层签名算法 */
    struct dcur a = {alg, alg_len, 0};
    int t2, l2;
    const uint8_t *oid;
    if (!d_next(&a, &t2, &oid, &l2) || t2 != 0x06) {
        return 0;
    }
    c->alg = alg_from_oid(oid, l2);
    if (!c->alg) {
        return 0;
    }

    /* TBS */
    struct dcur t = {tbs, tbs_len, 0};
    int tt, tl;
    int before = 0;
    const uint8_t *tv;
    if (!d_next(&t, &tt, &tv, &tl)) {
        return 0;
    }
    if (tt == 0xa0) { /* version */
        if (!d_next(&t, &tt, &tv, &tl)) {
            return 0;
        }
    }
    /* serial */
    if (tt != 0x02) {
        return 0;
    }
    /* signature algid */
    if (!d_next(&t, &tt, &tv, &tl) || tt != 0x30) {
        return 0;
    }
    /* issuer */
    before = t.i;
    if (!d_next(&t, &tt, &tv, &tl) || tt != 0x30) {
        return 0;
    }
    c->issuer = tbs + before;
    c->issuer_len = t.i - before;

    /* validity：两个时间（UTCTime 0x17 / GeneralizedTime 0x18） */
    if (!d_next(&t, &tt, &tv, &tl) || tt != 0x30) {
        return 0;
    }
    {
        struct dcur v = {tv, tl, 0};
        int vt, vl;
        const uint8_t *vv;
        if (d_next(&v, &vt, &vv, &vl)) {
            c->nb_key = time_key(vv, vl);
        }
        if (d_next(&v, &vt, &vv, &vl)) {
            c->na_key = time_key(vv, vl);
        }
    }
    /* subject */
    before = t.i;
    if (!d_next(&t, &tt, &tv, &tl) || tt != 0x30) {
        return 0;
    }
    c->subject = tbs + before;
    c->subject_len = t.i - before;
    name_cn(c->subject, c->subject_len, c->cn, sizeof(c->cn));

    /* SPKI */
    before = t.i;
    if (!d_next(&t, &tt, &tv, &tl) || tt != 0x30) {
        return 0;
    }
    if (!parse_spki(c, tv, tl)) {
        return 0;
    }
    /* 可选段 */
    while (t.i < t.n) {
        if (!d_next(&t, &tt, &tv, &tl)) {
            break;
        }
        if (tt == 0xa3) {
            parse_exts(c, tv, tl);
        }
    }
    return 1;
}

/* ---------- 签名校验 ---------- */
static int hash_by_alg(int alg, const uint8_t *m, int mlen, uint8_t *out, int *outlen) {
    if (alg == 1 || alg == 3) {
        sha256(m, mlen, out);
        *outlen = 32;
        return 1;
    }
    if (alg == 2 || alg == 4) {
        sha384(m, mlen, out);
        *outlen = 48;
        return 1;
    }
    if (alg == 5) {
        sha512(m, mlen, out);
        *outlen = 64;
        return 1;
    }
    return 0;
}

int x509_sig_check(const struct x509_key *k, int alg, const uint8_t *msg, int mlen, const uint8_t *sig,
                   int siglen) {
    uint8_t h[64];
    int hlen;
    if (!hash_by_alg(alg, msg, mlen, h, &hlen)) {
        return 0;
    }
    if (k->kind == 1) {
        if (alg != 1 && alg != 2) {
            return 0;
        }
        return ecdsa_verify(k->curve, k->pub, k->publen, h, hlen, sig, siglen);
    }
    if (k->kind == 2) {
        if (alg != 3 && alg != 4 && alg != 5) {
            return 0;
        }
        int id = alg == 3 ? 2 : (alg == 4 ? 3 : 4);
        return rsa_pkcs1_verify(k->n, k->nlen, k->e, k->elen, sig, siglen, h, hlen, id);
    }
    return 0;
}

int x509_leaf_key(const uint8_t *der, int len, struct x509_key *k) {
    struct cert c;
    if (!cert_parse(der, len, &c)) {
        return 0;
    }
    k->kind = c.kind;
    k->curve = c.curve;
    k->pub = c.ec_pub;
    k->publen = c.ec_pub_len;
    k->n = c.rsa_n;
    k->nlen = c.rsa_n_len;
    k->e = c.rsa_e;
    k->elen = c.rsa_e_len;
    return 1;
}

static void key_of(const struct cert *c, struct x509_key *k) {
    k->kind = c->kind;
    k->curve = c->curve;
    k->pub = c->ec_pub;
    k->publen = c->ec_pub_len;
    k->n = c->rsa_n;
    k->nlen = c->rsa_n_len;
    k->e = c->rsa_e;
    k->elen = c->rsa_e_len;
}

/* ---------- 域名比对 ---------- */
static int host_match(const char *pat, int patlen, const char *host) {
    /* 通配只允许最左一整段：*.example.com */
    if (patlen > 2 && pat[0] == '*' && pat[1] == '.') {
        int i = 0;
        while (host[i] && host[i] != '.') {
            i++;
        }
        if (host[i] != '.') {
            return 0;
        }
        int j = 1;
        int k = i;
        while (j < patlen && host[k]) {
            if (pat[j] != host[k]) {
                return 0;
            }
            j++;
            k++;
        }
        /* SAN 里的名字不是以 0 结尾的，长度只认 patlen */
        return j == patlen && host[k] == 0;
    }
    int i = 0;
    while (i < patlen && host[i]) {
        if (pat[i] != host[i]) {
            return 0;
        }
        i++;
    }
    return i == patlen && host[i] == 0;
}

static int san_matches(const struct cert *c, const char *host) {
    if (!c->san) {
        return 0;
    }
    struct dcur d = {c->san, c->san_len, 0};
    int tag, l;
    const uint8_t *seq;
    if (!d_next(&d, &tag, &seq, &l) || tag != 0x30) {
        return 0;
    }
    struct dcur s = {seq, l, 0};
    while (s.i < s.n) {
        int t, ln;
        const uint8_t *v;
        if (!d_next(&s, &t, &v, &ln)) {
            return 0;
        }
        if (t == 0x82) {
            if (host_match((const char *)v, ln, host)) {
                return 1;
            }
        }
    }
    return 0;
}

/* ---------- 信任根 ---------- */
static const uint8_t *root_by_subject(const uint8_t *subject, int slen, const char **root_name) {
    for (int i = 0; i < g_root_count; i++) {
        struct cert c;
        if (!cert_parse(g_roots[i].der, g_roots[i].len, &c)) {
            continue;
        }
        if (c.subject_len == slen) {
            int same = 1;
            for (int j = 0; j < slen; j++) {
                if (c.subject[j] != subject[j]) {
                    same = 0;
                    break;
                }
            }
            if (same) {
                /* 测试环境网关根要用最刺眼的方式标出来，不能混进公共 CA 里装正常 */
                if (g_roots[i].der == g_root_testenv) {
                    *root_name = "TEST-ENV alb gateway, NOT a public CA";
                } else {
                    *root_name = c.cn;
                }
                return g_roots[i].der;
            }
        }
    }
    return 0;
}

/* ---------- 验一条链 ---------- */
int x509_verify(const uint8_t **ders, const int *lens, int count, const char *host, char *why,
                int whycap, char *cn_out, int cncap) {
    if (count < 1) {
        msg2(why, whycap, "no certificate", 0);
        return 0;
    }
    struct cert leaf;
    if (!cert_parse(ders[0], lens[0], &leaf)) {
        msg2(why, whycap, "leaf parse failed", 0);
        return 0;
    }
    if (cn_out && cncap > 0) {
        int i = 0;
        while (leaf.cn[i] && i < cncap - 1) {
            cn_out[i] = leaf.cn[i];
            i++;
        }
        cn_out[i] = 0;
    }
    if (!san_matches(&leaf, host)) {
        msg2(why, whycap, "hostname mismatch for ", host);
        return 0;
    }
    {
        int64_t now = now_key();
        struct rtc_time rt;
        if (rtc_read(&rt)) {
            kprintf("[x509] validity: today %u-%02u-%02u, cert %u-%02u-%02u .. %u-%02u-%02u\n",
                    (unsigned)rt.year, (unsigned)rt.mon, (unsigned)rt.day,
                    (unsigned)(leaf.nb_key / 10000000000LL % 10000),
                    (unsigned)(leaf.nb_key / 100000000LL % 100),
                    (unsigned)(leaf.nb_key / 1000000LL % 100),
                    (unsigned)(leaf.na_key / 10000000000LL % 10000),
                    (unsigned)(leaf.na_key / 100000000LL % 100),
                    (unsigned)(leaf.na_key / 1000000LL % 100));
        } else {
            kprintf("[x509] validity: rtc unreadable, window not enforced\n");
        }
        if (!cert_time_ok(&leaf, now)) {
            msg2(why, whycap, "cert out of validity window for ", host);
            return 0;
        }
        for (int i = 1; i < count; i++) {
            struct cert mid;
            if (cert_parse(ders[i], lens[i], &mid) && !cert_time_ok(&mid, now)) {
                msg_depth(why, whycap, "chain cert out of validity window at depth ", i);
                return 0;
            }
        }
    }
    for (int i = 0; i + 1 < count; i++) {
        struct cert a, b;
        if (!cert_parse(ders[i], lens[i], &a) || !cert_parse(ders[i + 1], lens[i + 1], &b)) {
            msg_depth(why, whycap, "chain parse failed at depth ", i);
            return 0;
        }
        struct x509_key k;
        key_of(&b, &k);
        if (!x509_sig_check(&k, a.alg, a.tbs, a.tbs_len, a.sig, a.sig_len)) {
            msg_depth(why, whycap, "bad signature at depth ", i);
            return 0;
        }
    }
    struct cert last;
    if (!cert_parse(ders[count - 1], lens[count - 1], &last)) {
        msg2(why, whycap, "tail parse failed", 0);
        return 0;
    }
    const char *root_name = 0;
    const uint8_t *root = root_by_subject(last.issuer, last.issuer_len, &root_name);
    if (!root) {
        msg2(why, whycap, "unknown root: ", last.cn);
        return 0;
    }
    /* 若最后一跳不是自签名，就用根验它 */
    if (last.subject_len != last.issuer_len) {
        struct cert r;
        int rlen = 0;
        for (int i = 0; i < g_root_count; i++) {
            if (g_roots[i].der == root) {
                rlen = g_roots[i].len;
            }
        }
        if (!rlen || !cert_parse(root, rlen, &r)) {
            msg2(why, whycap, "root parse failed", 0);
            return 0;
        }
        struct x509_key k;
        key_of(&r, &k);
        if (!x509_sig_check(&k, last.alg, last.tbs, last.tbs_len, last.sig, last.sig_len)) {
            msg2(why, whycap, "last hop signature bad", 0);
            return 0;
        }
    }
    if (root_name) {
        msg2(why, whycap, "ok: ", root_name);
    }
    return 1;
}
