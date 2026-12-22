#include "k.h"

/* 第二十四批：公钥验签的底座。
 *
 * 这里只做"验"，不做"签"：内核没有私钥，也永远不该有。
 * 大数固定 2048 位（32 肢 × 64 位），够 RSA-2048 与 P-256/P-384 用。
 * 所有循环形状都与输入无关（公钥验签本来没有秘密数据），所以不做侧信道对抗，
 * 这一点必须写清楚，别让人误会这套东西能拿去签名。
 */

#define BN_LIMBS 32

typedef struct {
    uint64_t v[BN_LIMBS];
} bn;

/* ---------- 大数基础 ---------- */
static void bn_zero(bn *a) {
    for (int i = 0; i < BN_LIMBS; i++) {
        a->v[i] = 0;
    }
}

static void bn_copy(bn *d, const bn *s) {
    for (int i = 0; i < BN_LIMBS; i++) {
        d->v[i] = s->v[i];
    }
}

static void bn_from_bytes(bn *a, const uint8_t *p, int len) {
    bn_zero(a);
    for (int i = 0; i < len; i++) {
        int bit = (len - 1 - i) * 8;
        a->v[bit / 64] |= (uint64_t)p[i] << (bit % 64);
    }
}

static void bn_to_bytes(const bn *a, uint8_t *p, int len) {
    for (int i = 0; i < len; i++) {
        int bit = (len - 1 - i) * 8;
        p[i] = (uint8_t)(a->v[bit / 64] >> (bit % 64));
    }
}

static int bn_cmp_n(const bn *a, const bn *b, int nl) {
    for (int i = nl - 1; i >= 0; i--) {
        if (a->v[i] != b->v[i]) {
            return a->v[i] > b->v[i] ? 1 : -1;
        }
    }
    return 0;
}

static int bn_is_zero_n(const bn *a, int nl) {
    for (int i = 0; i < nl; i++) {
        if (a->v[i]) {
            return 0;
        }
    }
    return 1;
}

static void bn_sub_n(bn *r, const bn *a, const bn *b, int nl) {
    uint64_t borrow = 0;
    for (int i = 0; i < nl; i++) {
        __uint128_t d = (__uint128_t)a->v[i] - b->v[i] - borrow;
        r->v[i] = (uint64_t)d;
        borrow = (uint64_t)(d >> 64) & 1;
    }
    for (int i = nl; i < BN_LIMBS; i++) {
        r->v[i] = 0;
    }
}

static int bn_bits_n(const bn *a, int nl) {
    for (int i = nl - 1; i >= 0; i--) {
        if (a->v[i]) {
            for (int b = 63; b >= 0; b--) {
                if ((a->v[i] >> b) & 1) {
                    return i * 64 + b + 1;
                }
            }
        }
    }
    return 0;
}

static int bn_bit(const bn *a, int i) { return (int)((a->v[i / 64] >> (i % 64)) & 1); }

static void bn_hex(bn *a, const char *hex) {
    bn_zero(a);
    int n = 0;
    while (hex[n]) {
        n++;
    }
    int limb = 0;
    for (int i = n - 1; i >= 0; i--) {
        int d;
        char ch = hex[i];
        if (ch >= '0' && ch <= '9') {
            d = ch - '0';
        } else if (ch >= 'a' && ch <= 'f') {
            d = ch - 'a' + 10;
        } else if (ch >= 'A' && ch <= 'F') {
            d = ch - 'A' + 10;
        } else {
            continue;
        }
        a->v[limb / 16] |= (uint64_t)d << ((limb % 16) * 4);
        limb++;
    }
}

/* ---------- Montgomery ---------- */
struct mont {
    bn n;
    int nl;
    uint64_t n0;
    bn r2;
};

static void mont_init(struct mont *m, const bn *n, int nl) {
    m->nl = nl;
    bn_copy(&m->n, n);
    uint64_t inv = 1;
    for (int i = 0; i < 6; i++) {
        inv *= 2 - n->v[0] * inv;
    }
    m->n0 = (uint64_t)0 - inv;
    bn r;
    bn_zero(&r);
    r.v[0] = 1;
    for (int i = 0; i < 128 * nl; i++) {
        uint64_t carry = r.v[nl - 1] >> 63;
        for (int j = nl - 1; j > 0; j--) {
            r.v[j] = (r.v[j] << 1) | (r.v[j - 1] >> 63);
        }
        r.v[0] <<= 1;
        int ge = bn_cmp_n(&r, n, nl) >= 0;
        if (carry || ge) {
            bn t;
            bn_sub_n(&t, &r, n, nl);
            bn_copy(&r, &t);
        }
    }
    bn_copy(&m->r2, &r);
}

/* CIOS：r = a*b*R^-1 mod n */
static void mont_mul(const struct mont *m, bn *r, const bn *a, const bn *b) {
    int nl = m->nl;
    uint64_t t[BN_LIMBS + 2];
    for (int i = 0; i <= nl + 1; i++) {
        t[i] = 0;
    }
    for (int i = 0; i < nl; i++) {
        uint64_t carry = 0;
        for (int j = 0; j < nl; j++) {
            __uint128_t s = (__uint128_t)a->v[j] * b->v[i] + t[j] + carry;
            t[j] = (uint64_t)s;
            carry = (uint64_t)(s >> 64);
        }
        __uint128_t s2 = (__uint128_t)t[nl] + carry;
        t[nl] = (uint64_t)s2;
        t[nl + 1] = (uint64_t)(s2 >> 64);

        uint64_t u = t[0] * m->n0;
        __uint128_t s3 = (__uint128_t)u * m->n.v[0] + t[0];
        carry = (uint64_t)(s3 >> 64);
        for (int j = 1; j < nl; j++) {
            __uint128_t s4 = (__uint128_t)u * m->n.v[j] + t[j] + carry;
            t[j - 1] = (uint64_t)s4;
            carry = (uint64_t)(s4 >> 64);
        }
        __uint128_t s5 = (__uint128_t)t[nl] + carry;
        t[nl - 1] = (uint64_t)s5;
        t[nl] = t[nl + 1] + (uint64_t)(s5 >> 64);
    }
    bn out;
    bn_zero(&out);
    for (int i = 0; i < nl; i++) {
        out.v[i] = t[i];
    }
    if (t[nl] || bn_cmp_n(&out, &m->n, nl) >= 0) {
        bn t2;
        bn_sub_n(&t2, &out, &m->n, nl);
        bn_copy(&out, &t2);
    }
    bn_copy(r, &out);
}

static void mont_to(const struct mont *m, bn *r, const bn *a) { mont_mul(m, r, a, &m->r2); }

static void mont_from(const struct mont *m, bn *r, const bn *a) {
    bn one;
    bn_zero(&one);
    one.v[0] = 1;
    mont_mul(m, r, a, &one);
}

/* r = base^exp mod n：base 普通表示，exp 为大端字节串 */
static void mont_pow(const struct mont *m, bn *r, const bn *base, const uint8_t *exp, int explen) {
    bn acc, b;
    bn_zero(&acc);
    acc.v[0] = 1;
    mont_to(m, &acc, &acc);
    mont_to(m, &b, base);
    int started = 0;
    for (int i = 0; i < explen * 8; i++) {
        int bit = (exp[i / 8] >> (7 - (i % 8))) & 1;
        if (!started && !bit) {
            continue;
        }
        if (started) {
            mont_mul(m, &acc, &acc, &acc);
        }
        if (bit) {
            mont_mul(m, &acc, &acc, &b);
            started = 1;
        }
    }
    mont_from(m, r, &acc);
}

/* a*b mod n，进出都是普通表示 */
static void mod_mul_plain(const struct mont *m, bn *r, const bn *a, const bn *b) {
    bn am, bm, rm;
    mont_to(m, &am, a);
    mont_to(m, &bm, b);
    mont_mul(m, &rm, &am, &bm);
    mont_from(m, r, &rm);
}

/* ---------- 椭圆曲线 ---------- */
struct curve {
    int nl;
    struct mont mp;
    struct mont mn;
    bn p;
    bn a_plain;
    bn b_m;
    bn gx_m, gy_m;
};

typedef struct {
    bn x, y, z;
    int inf;
} pt;

/* CURVE_P256/P384 在 k.h 里已经有一份，这里别再定义一遍 */

static struct curve g_c256, g_c384;
static int g_curves_ready;

static void curve_setup(struct curve *c, int nl, const char *phex, const char *bhex, const char *gxhex,
                        const char *gyhex, const char *nhex) {
    bn p, b, gx, gy, nh, a;
    bn_hex(&p, phex);
    bn_hex(&b, bhex);
    bn_hex(&gx, gxhex);
    bn_hex(&gy, gyhex);
    bn_hex(&nh, nhex);
    c->nl = nl;
    bn_copy(&c->p, &p);
    mont_init(&c->mp, &p, nl);
    mont_init(&c->mn, &nh, nl);
    bn_copy(&a, &p);
    bn sub_one;
    bn_zero(&sub_one);
    sub_one.v[0] = 3;
    bn_sub_n(&a, &p, &sub_one, nl);
    bn_copy(&c->a_plain, &a);
    mont_to(&c->mp, &c->b_m, &b);
    mont_to(&c->mp, &c->gx_m, &gx);
    mont_to(&c->mp, &c->gy_m, &gy);
}

static void curves_init(void) {
    if (g_curves_ready) {
        return;
    }
    curve_setup(&g_c256, 4, "ffffffff00000001000000000000000000000000ffffffffffffffffffffffff",
                "5ac635d8aa3a93e7b3ebbd55769886bc651d06b0cc53b0f63bce3c3e27d2604b",
                "6b17d1f2e12c4247f8bce6e563a440f277037d812deb33a0f4a13945d898c296",
                "4fe342e2fe1a7f9b8ee7eb4a7c0f9e162bce33576b315ececbb6406837bf51f5",
                "ffffffff00000000ffffffffffffffffbce6faada7179e84f3b9cac2fc632551");
    curve_setup(&g_c384, 6,
                "fffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffeffffffff000000000000"
                "0000ffffffff",
                "b3312fa7e23ee7e4988e056be3f82d19181d9c6efe8141120314088f5013875ac656398d8a2ed19d2a85"
                "c8edd3ec2aef",
                "aa87ca22be8b05378eb1c71ef320ad746e1d3b628ba79b9859f741e082542a385502f25dbf55296c3a54"
                "5e3872760ab7",
                "3617de4a96262c6f5d9e98bf9292dc29f8f41dbd289a147ce9da3113b5f0b8c00a60b1ce1d7e819d7a43"
                "1d7c90ea0e5f",
                "ffffffffffffffffffffffffffffffffffffffffffffffffc7634d81f4372ddf581a0db248b0a77aec"
                "ec196accc52973");
    g_curves_ready = 1;
}

static void f_add(const struct curve *c, bn *r, const bn *a, const bn *b) {
    /* 多留一肢做进位，别让 a+b 的溢出位被丢掉 */
    int nl = c->nl;
    uint64_t t[BN_LIMBS + 1];
    uint64_t carry = 0;
    for (int i = 0; i < nl; i++) {
        __uint128_t s = (__uint128_t)a->v[i] + b->v[i] + carry;
        t[i] = (uint64_t)s;
        carry = (uint64_t)(s >> 64);
    }
    t[nl] = carry;
    bn tt, pp;
    bn_zero(&tt);
    for (int i = 0; i <= nl; i++) {
        tt.v[i] = t[i];
    }
    bn_zero(&pp);
    bn_copy(&pp, &c->p);
    int ge = t[nl] != 0;
    if (!ge) {
        ge = bn_cmp_n(&tt, &pp, nl + 1) >= 0;
    }
    if (ge) {
        bn_sub_n(&tt, &tt, &pp, nl + 1);
    }
    bn_copy(r, &tt);
}

static void f_sub(const struct curve *c, bn *r, const bn *a, const bn *b) {
    bn t;
    if (bn_cmp_n(a, b, c->nl) >= 0) {
        bn_sub_n(&t, a, b, c->nl);
    } else {
        bn d;
        bn_sub_n(&d, b, a, c->nl);
        bn_sub_n(&t, &c->p, &d, c->nl);
    }
    bn_copy(r, &t);
}

static void f_mul(const struct curve *c, bn *r, const bn *a, const bn *b) { mont_mul(&c->mp, r, a, b); }

static void pt_set_inf(pt *p) {
    p->inf = 1;
    bn_zero(&p->x);
    bn_zero(&p->y);
    bn_zero(&p->z);
}

static void pt_set_g(const struct curve *c, pt *p) {
    p->inf = 0;
    bn_copy(&p->x, &c->gx_m);
    bn_copy(&p->y, &c->gy_m);
    bn_zero(&p->z);
    p->z.v[0] = 1;
    mont_to(&c->mp, &p->z, &p->z);
}

static int pt_is_inf(const pt *p) { return p->inf || bn_is_zero_n(&p->z, BN_LIMBS); }

static void pt_double(const struct curve *c, pt *r, const pt *p) {
    if (pt_is_inf(p)) {
        pt_set_inf(r);
        return;
    }
    /* 先把输入拷成局部量：调用点常常是 r == p（自加），边算边写会踩掉 Z 与 Y */
    bn px, py, pz;
    bn_copy(&px, &p->x);
    bn_copy(&py, &p->y);
    bn_copy(&pz, &p->z);
    bn A, B, C, D, E, F, t1, z4, three_x, ax, a_m;
    f_mul(c, &A, &px, &px);
    f_mul(c, &B, &py, &py);
    f_mul(c, &C, &B, &B);
    f_add(c, &t1, &px, &B);
    f_mul(c, &t1, &t1, &t1);
    f_sub(c, &t1, &t1, &A);
    f_sub(c, &t1, &t1, &C);
    f_add(c, &D, &t1, &t1);
    f_add(c, &three_x, &A, &A);
    f_add(c, &three_x, &three_x, &A);
    f_mul(c, &z4, &pz, &pz);
    f_mul(c, &z4, &z4, &z4);
    mont_to(&c->mp, &a_m, &c->a_plain);
    f_mul(c, &ax, &a_m, &z4);
    f_add(c, &E, &three_x, &ax);
    f_mul(c, &F, &E, &E);
    f_add(c, &t1, &D, &D);
    f_sub(c, &r->x, &F, &t1);
    f_sub(c, &t1, &D, &r->x);
    f_mul(c, &t1, &E, &t1);
    bn c8;
    bn_copy(&c8, &C);
    for (int i = 0; i < 3; i++) {
        f_add(c, &c8, &c8, &c8);
    }
    f_sub(c, &r->y, &t1, &c8);
    f_mul(c, &t1, &py, &pz);
    f_add(c, &r->z, &t1, &t1);
    r->inf = 0;
}

static void pt_add(const struct curve *c, pt *r, const pt *p, const pt *q) {
    if (pt_is_inf(p)) {
        *r = *q;
        return;
    }
    if (pt_is_inf(q)) {
        *r = *p;
        return;
    }
    bn px, py, pz, qx, qy, qz;
    bn_copy(&px, &p->x);
    bn_copy(&py, &p->y);
    bn_copy(&pz, &p->z);
    bn_copy(&qx, &q->x);
    bn_copy(&qy, &q->y);
    bn_copy(&qz, &q->z);
    bn z1z1, z2z2, u1, u2, s1, s2, h, rr, hh, hhh, v, t;
    f_mul(c, &z1z1, &pz, &pz);
    f_mul(c, &z2z2, &qz, &qz);
    f_mul(c, &u1, &px, &z2z2);
    f_mul(c, &u2, &qx, &z1z1);
    f_mul(c, &s1, &py, &qz);
    f_mul(c, &s1, &s1, &z2z2);
    f_mul(c, &s2, &qy, &pz);
    f_mul(c, &s2, &s2, &z1z1);
    if (bn_cmp_n(&u1, &u2, c->nl) == 0) {
        if (bn_cmp_n(&s1, &s2, c->nl) == 0) {
            pt_double(c, r, p);
            return;
        }
        pt_set_inf(r);
        return;
    }
    f_sub(c, &h, &u2, &u1);
    f_sub(c, &rr, &s2, &s1);
    f_mul(c, &hh, &h, &h);
    f_mul(c, &hhh, &hh, &h);
    f_mul(c, &v, &u1, &hh);
    f_mul(c, &t, &rr, &rr);
    f_sub(c, &t, &t, &hhh);
    f_sub(c, &t, &t, &v);
    f_sub(c, &t, &t, &v);
    bn x3;
    bn_copy(&x3, &t);
    f_sub(c, &t, &v, &x3);
    f_mul(c, &t, &rr, &t);
    f_mul(c, &s1, &s1, &hhh);
    bn y3;
    f_sub(c, &y3, &t, &s1);
    f_mul(c, &t, &pz, &qz);
    f_mul(c, &r->z, &t, &h);
    bn_copy(&r->x, &x3);
    bn_copy(&r->y, &y3);
    r->inf = 0;
}

static void pt_mul(const struct curve *c, pt *r, const pt *p, const bn *k, int kbits) {
    pt acc, base;
    pt_set_inf(&acc);
    base = *p;
    for (int i = kbits - 1; i >= 0; i--) {
        pt_double(c, &acc, &acc);
        if (bn_bit(k, i)) {
            pt_add(c, &acc, &acc, &base);
        }
    }
    *r = acc;
}

/* 仿射 x = X/Z^2 */
static void pt_affine_x(const struct curve *c, bn *out, const pt *p) {
    bn zinv, zinv2, x;
    uint8_t exp[48];
    int nbytes = c->nl * 8;
    bn e;
    bn sub_two;
    bn_zero(&sub_two);
    sub_two.v[0] = 2;
    bn_sub_n(&e, &c->p, &sub_two, c->nl);
    bn_to_bytes(&e, exp, nbytes);
    /* p->z 是蒙域表示，先换回普通表示再取逆，否则幂运算里会多乘一个 R */
    bn zplain;
    mont_from(&c->mp, &zplain, &p->z);
    mont_pow(&c->mp, &zinv, &zplain, exp, nbytes);
    mont_to(&c->mp, &zinv2, &zinv);
    f_mul(c, &zinv2, &zinv2, &zinv2);
    /* zinv2 现在是 Z^-2 的蒙域表示（经 to 再平方） */
    f_mul(c, &x, &p->x, &zinv2);
    mont_from(&c->mp, out, &x);
}

/* ---------- ECDSA 验签 ---------- */
static int der_read_tlv(const uint8_t *p, int n, int *tag, int *len, const uint8_t **val) {
    if (n < 2) {
        return 0;
    }
    *tag = p[0];
    int i = 1;
    int l = p[i++];
    if (l & 0x80) {
        int k = l & 0x7f;
        if (k < 1 || k > 3 || i + k > n) {
            return 0;
        }
        l = 0;
        for (int j = 0; j < k; j++) {
            l = (l << 8) | p[i++];
        }
    }
    if (i + l > n) {
        return 0;
    }
    *len = l;
    *val = p + i;
    return i + l;
}

static void bn_from_der_int(bn *a, const uint8_t *p, int len) {
    int i = 0;
    while (i < len - 1 && p[i] == 0) {
        i++;
    }
    bn_zero(a);
    bn_from_bytes(a, p + i, len - i);
}

int ecdsa_verify(int curve_id, const uint8_t *pub, int publen, const uint8_t *hash, int hlen,
                 const uint8_t *sig, int siglen) {
    curves_init();
    const struct curve *c = curve_id == CURVE_P256 ? &g_c256 : &g_c384;
    if (curve_id != CURVE_P256 && curve_id != CURVE_P384) {
        return 0;
    }
    /* 签名：SEQUENCE { INTEGER r, INTEGER s } */
    int tag, len;
    const uint8_t *v;
    int used = der_read_tlv(sig, siglen, &tag, &len, &v);
    if (!used || tag != 0x30) {
        return 0;
    }
    int t2, l2;
    const uint8_t *vr;
    int used2 = der_read_tlv(v, len, &t2, &l2, &vr);
    if (!used2 || t2 != 0x02) {
        return 0;
    }
    bn r, s;
    bn_from_der_int(&r, vr, l2);
    int t3, l3;
    const uint8_t *vs;
    int used3 = der_read_tlv(v + used2, len - used2, &t3, &l3, &vs);
    if (!used3 || t3 != 0x02) {
        return 0;
    }
    bn_from_der_int(&s, vs, l3);

    int nl = c->nl;
    bn n_plain;
    bn_copy(&n_plain, &c->mn.n);
    if (bn_is_zero_n(&r, nl) || bn_is_zero_n(&s, nl)) {
        return 0;
    }
    if (bn_cmp_n(&r, &n_plain, nl) >= 0 || bn_cmp_n(&s, &n_plain, nl) >= 0) {
        return 0;
    }

    /* e：哈希比阶长就截左边，比阶短就整个拿来当整数（不是左移补零） */
    bn e;
    int nbytes = nl * 8;
    int use = hlen < nbytes ? hlen : nbytes;
    bn_from_bytes(&e, hash, use);
    bn em;
    /* 哈希最左 nl*8 字节可能 >= n，减一次即可（P-256 里 n 只比 2^256 小一点点） */
    bn_copy(&em, &e);
    if (bn_cmp_n(&em, &n_plain, nl) >= 0) {
        bn_sub_n(&em, &em, &n_plain, nl);
    }

    /* w = s^-1 mod n = s^(n-2) mod n */
    bn expo, sub_two, w;
    bn_zero(&sub_two);
    sub_two.v[0] = 2;
    bn_sub_n(&expo, &n_plain, &sub_two, nl);
    uint8_t xb[48];
    bn_to_bytes(&expo, xb, nbytes);
    mont_pow(&c->mn, &w, &s, xb, nbytes);

    bn u1, u2;
    mod_mul_plain(&c->mn, &u1, &em, &w);
    mod_mul_plain(&c->mn, &u2, &r, &w);

    /* R = u1*G + u2*Q */
    pt G, Q, P1, P2, P;
    pt_set_g(c, &G);
    if (publen != 1 + 2 * nbytes || pub[0] != 0x04) {
        return 0;
    }
    bn qx, qy;
    bn_from_bytes(&qx, pub + 1, nbytes);
    bn_from_bytes(&qy, pub + 1 + nbytes, nbytes);
    Q.inf = 0;
    mont_to(&c->mp, &Q.x, &qx);
    mont_to(&c->mp, &Q.y, &qy);
    bn_zero(&Q.z);
    Q.z.v[0] = 1;
    mont_to(&c->mp, &Q.z, &Q.z);

    pt_mul(c, &P1, &G, &u1, bn_bits_n(&u1, nl));
    pt_mul(c, &P2, &Q, &u2, bn_bits_n(&u2, nl));
    pt_add(c, &P, &P1, &P2);
    if (pt_is_inf(&P)) {
        return 0;
    }
    bn x;
    pt_affine_x(c, &x, &P);
#ifdef PK_DEBUG
    {
        uint8_t b1[48], b2[48], b3[48];
        bn_to_bytes(&w, b1, nbytes);
        bn_to_bytes(&u1, b2, nbytes);
        bn_to_bytes(&u2, b3, nbytes);
        kprintf("[pkdbg] w=");
        for (int i = 0; i < nbytes; i++) kprintf("%02x", b1[i]);
        kprintf("\n[pkdbg] u1=");
        for (int i = 0; i < nbytes; i++) kprintf("%02x", b2[i]);
        kprintf("\n[pkdbg] u2=");
        for (int i = 0; i < nbytes; i++) kprintf("%02x", b3[i]);
        bn_to_bytes(&x, b1, nbytes);
        kprintf("\n[pkdbg] X=");
        for (int i = 0; i < nbytes; i++) kprintf("%02x", b1[i]);
        kprintf("\n");
    }
#endif
    if (bn_cmp_n(&x, &n_plain, nl) >= 0) {
        bn_sub_n(&x, &x, &n_plain, nl);
    }
    return bn_cmp_n(&x, &r, nl) == 0;
}

/* ---------- RSA PKCS#1 v1.5 验签 ---------- */
static const uint8_t DI_SHA256[] = {0x30, 0x31, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01,
                                    0x65, 0x03, 0x04, 0x02, 0x01, 0x05, 0x00, 0x04, 0x20};
static const uint8_t DI_SHA384[] = {0x30, 0x41, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01,
                                    0x65, 0x03, 0x04, 0x02, 0x02, 0x05, 0x00, 0x04, 0x30};
static const uint8_t DI_SHA512[] = {0x30, 0x51, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01,
                                    0x65, 0x03, 0x04, 0x02, 0x03, 0x05, 0x00, 0x04, 0x40};

int rsa_pkcs1_verify(const uint8_t *n, int nlen, const uint8_t *e, int elen, const uint8_t *sig,
                     int siglen, const uint8_t *hash, int hlen, int hash_id) {
    const uint8_t *di = 0;
    int dilen = 0;
    if (hash_id == 2 && hlen == 32) {
        di = DI_SHA256;
        dilen = sizeof(DI_SHA256);
    } else if (hash_id == 3 && hlen == 48) {
        di = DI_SHA384;
        dilen = sizeof(DI_SHA384);
    } else if (hash_id == 4 && hlen == 64) {
        di = DI_SHA512;
        dilen = sizeof(DI_SHA512);
    } else {
        return 0;
    }
    if (siglen != nlen || nlen > 256) {
        return 0;
    }
    bn N, S, M;
    bn_from_bytes(&N, n, nlen);
    bn_from_bytes(&S, sig, siglen);
    if (bn_cmp_n(&S, &N, BN_LIMBS) >= 0) {
        return 0;
    }
    int nl = (nlen + 7) / 8;
    struct mont mn;
    mont_init(&mn, &N, nl);
    /* 指数可能只有 3 字节，补成大端 */
    mont_pow(&mn, &M, &S, e, elen);
    uint8_t em[256];
    bn_to_bytes(&M, em, nlen);

    /* 期望：00 01 FF..FF 00 DigestInfo||hash */
    int need = 3 + dilen + hlen;
    if (nlen < need + 8) {
        return 0;
    }
    if (em[0] != 0x00 || em[1] != 0x01) {
        return 0;
    }
    int i = 2;
    while (i < nlen && em[i] == 0xff) {
        i++;
    }
    if (i < 10 || em[i] != 0x00) {
        return 0;
    }
    i++;
    if (nlen - i != dilen + hlen) {
        return 0;
    }
    int diff = 0;
    for (int k = 0; k < dilen; k++) {
        diff |= em[i + k] ^ di[k];
    }
    for (int k = 0; k < hlen; k++) {
        diff |= em[i + dilen + k] ^ hash[k];
    }
    return diff == 0;
}
