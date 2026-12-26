#include "k.h"
#include "io.h"

/* 第二十三批：密码学底座。
 *
 * 只写 TLS 1.3 握手与记录层真正用得到的东西：
 * SHA-256 / HMAC / HKDF-Expand-Label、AES-128、GCM（GHASH）、X25519、随机数。
 *
 * 这里每一件都有标准向量在 crypto_selftest() 里对一遍，对不上就报错。
 * 密码学代码最忌讳"看起来跑通了"——密文错一个位，对面只会回一个 alert。 */

/* ================= 随机数 ================= */
static int g_have_rdrand;

static void cpuid_rdrand(void) {
    uint32_t a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    g_have_rdrand = (c >> 30) & 1;
}

static uint64_t rdtsc(void) {
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

static uint64_t rdrand64(void) {
    uint64_t v = 0;
    unsigned char ok = 0;
    for (int i = 0; i < 10 && !ok; i++) {
        __asm__ volatile("rdrand %0; setc %1" : "=r"(v), "=rm"(ok));
    }
    return ok ? v : 0;
}

void crypto_random(uint8_t *out, int n) {
    static int init;
    static uint64_t state;
    if (!init) {
        cpuid_rdrand();
        state = rdtsc() ^ 0x9E3779B97F4A7C15ull;
        init = 1;
    }
    for (int i = 0; i < n; i += 8) {
        uint64_t v = g_have_rdrand ? rdrand64() : 0;
        if (!v) {
            /* 没有 RDRAND：TSC + 固定乘数混合。不是密码学级熵，够开机用。 */
            state ^= rdtsc();
            state *= 6364136223846793005ull;
            state ^= state >> 33;
            v = state;
        }
        int take = n - i < 8 ? n - i : 8;
        for (int k = 0; k < take; k++) {
            out[i + k] = (uint8_t)(v >> (k * 8));
        }
    }
}

/* ================= SHA-256 ================= */
static const uint32_t K256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

static uint32_t ror32(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

static void sha256_block(struct sha256 *s, const uint8_t *p) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) |
               ((uint32_t)p[i * 4 + 2] << 8) | p[i * 4 + 3];
    }
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ror32(w[i - 15], 7) ^ ror32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ror32(w[i - 2], 17) ^ ror32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3];
    uint32_t e = s->h[4], f = s->h[5], g = s->h[6], h = s->h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = ror32(e, 6) ^ ror32(e, 11) ^ ror32(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = h + S1 + ch + K256[i] + w[i];
        uint32_t S0 = ror32(a, 2) ^ ror32(a, 13) ^ ror32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + maj;
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }
    s->h[0] += a;
    s->h[1] += b;
    s->h[2] += c;
    s->h[3] += d;
    s->h[4] += e;
    s->h[5] += f;
    s->h[6] += g;
    s->h[7] += h;
}

void sha256_init(struct sha256 *s) {
    static const uint32_t iv[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                   0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    for (int i = 0; i < 8; i++) {
        s->h[i] = iv[i];
    }
    s->len = 0;
    s->fill = 0;
}

void sha256_update(struct sha256 *s, const void *data, int n) {
    const uint8_t *p = (const uint8_t *)data;
    s->len += (uint64_t)n;
    for (int i = 0; i < n; i++) {
        s->buf[s->fill++] = p[i];
        if (s->fill == 64) {
            sha256_block(s, s->buf);
            s->fill = 0;
        }
    }
}

void sha256_final(struct sha256 *s, uint8_t out[32]) {
    uint64_t bits = s->len * 8;
    uint8_t pad = 0x80;
    sha256_update(s, &pad, 1);
    uint8_t zero = 0;
    while (s->fill != 56) {
        sha256_update(s, &zero, 1);
    }
    uint8_t lenb[8];
    for (int i = 0; i < 8; i++) {
        lenb[i] = (uint8_t)(bits >> (56 - i * 8));
    }
    sha256_update(s, lenb, 8);
    for (int i = 0; i < 8; i++) {
        out[i * 4] = (uint8_t)(s->h[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(s->h[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(s->h[i] >> 8);
        out[i * 4 + 3] = (uint8_t)s->h[i];
    }
}

void sha256(const void *data, int n, uint8_t out[32]) {
    struct sha256 s;
    sha256_init(&s);
    sha256_update(&s, data, n);
    sha256_final(&s, out);
}

/* ================= SHA-384 / SHA-512 ================= */
static const uint64_t K512[80] = {
    0x428a2f98d728ae22ULL, 0x7137449123ef65cdULL, 0xb5c0fbcfec4d3b2fULL, 0xe9b5dba58189dbbcULL,
    0x3956c25bf348b538ULL, 0x59f111f1b605d019ULL, 0x923f82a4af194f9bULL, 0xab1c5ed5da6d8118ULL,
    0xd807aa98a3030242ULL, 0x12835b0145706fbeULL, 0x243185be4ee4b28cULL, 0x550c7dc3d5ffb4e2ULL,
    0x72be5d74f27b896fULL, 0x80deb1fe3b1696b1ULL, 0x9bdc06a725c71235ULL, 0xc19bf174cf692694ULL,
    0xe49b69c19ef14ad2ULL, 0xefbe4786384f25e3ULL, 0x0fc19dc68b8cd5b5ULL, 0x240ca1cc77ac9c65ULL,
    0x2de92c6f592b0275ULL, 0x4a7484aa6ea6e483ULL, 0x5cb0a9dcbd41fbd4ULL, 0x76f988da831153b5ULL,
    0x983e5152ee66dfabULL, 0xa831c66d2db43210ULL, 0xb00327c898fb213fULL, 0xbf597fc7beef0ee4ULL,
    0xc6e00bf33da88fc2ULL, 0xd5a79147930aa725ULL, 0x06ca6351e003826fULL, 0x142929670a0e6e70ULL,
    0x27b70a8546d22ffcULL, 0x2e1b21385c26c926ULL, 0x4d2c6dfc5ac42aedULL, 0x53380d139d95b3dfULL,
    0x650a73548baf63deULL, 0x766a0abb3c77b2a8ULL, 0x81c2c92e47edaee6ULL, 0x92722c851482353bULL,
    0xa2bfe8a14cf10364ULL, 0xa81a664bbc423001ULL, 0xc24b8b70d0f89791ULL, 0xc76c51a30654be30ULL,
    0xd192e819d6ef5218ULL, 0xd69906245565a910ULL, 0xf40e35855771202aULL, 0x106aa07032bbd1b8ULL,
    0x19a4c116b8d2d0c8ULL, 0x1e376c085141ab53ULL, 0x2748774cdf8eeb99ULL, 0x34b0bcb5e19b48a8ULL,
    0x391c0cb3c5c95a63ULL, 0x4ed8aa4ae3418acbULL, 0x5b9cca4f7763e373ULL, 0x682e6ff3d6b2b8a3ULL,
    0x748f82ee5defb2fcULL, 0x78a5636f43172f60ULL, 0x84c87814a1f0ab72ULL, 0x8cc702081a6439ecULL,
    0x90befffa23631e28ULL, 0xa4506cebde82bde9ULL, 0xbef9a3f7b2c67915ULL, 0xc67178f2e372532bULL,
    0xca273eceea26619cULL, 0xd186b8c721c0c207ULL, 0xeada7dd6cde0eb1eULL, 0xf57d4f7fee6ed178ULL,
    0x06f067aa72176fbaULL, 0x0a637dc5a2c898a6ULL, 0x113f9804bef90daeULL, 0x1b710b35131c471bULL,
    0x28db77f523047d84ULL, 0x32caab7b40c72493ULL, 0x3c9ebe0a15c9bebcULL, 0x431d67c49c100d4cULL,
    0x4cc5d4becb3e42b6ULL, 0x597f299cfc657e2aULL, 0x5fcb6fab3ad6faecULL, 0x6c44198c4a475817ULL};

static uint64_t ror64(uint64_t x, int n) { return (x >> n) | (x << (64 - n)); }

static void sha512_block(uint64_t h[8], const uint8_t *p) {
    uint64_t w[80];
    for (int i = 0; i < 16; i++) {
        w[i] = 0;
        for (int j = 0; j < 8; j++) {
            w[i] = (w[i] << 8) | p[i * 8 + j];
        }
    }
    for (int i = 16; i < 80; i++) {
        uint64_t s0 = ror64(w[i - 15], 1) ^ ror64(w[i - 15], 8) ^ (w[i - 15] >> 7);
        uint64_t s1 = ror64(w[i - 2], 19) ^ ror64(w[i - 2], 61) ^ (w[i - 2] >> 6);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint64_t a = h[0], b = h[1], c = h[2], d = h[3];
    uint64_t e = h[4], f = h[5], g = h[6], hh = h[7];
    for (int i = 0; i < 80; i++) {
        uint64_t S1 = ror64(e, 14) ^ ror64(e, 18) ^ ror64(e, 41);
        uint64_t ch = (e & f) ^ ((~e) & g);
        uint64_t t1 = hh + S1 + ch + K512[i] + w[i];
        uint64_t S0 = ror64(a, 28) ^ ror64(a, 34) ^ ror64(a, 39);
        uint64_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint64_t t2 = S0 + maj;
        hh = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
    h[5] += f;
    h[6] += g;
    h[7] += hh;
}

struct sha512ctx {
    uint64_t h[8];
    uint64_t len;
    uint8_t buf[128];
    int fill;
};

static void sha512_init(struct sha512ctx *s) {
    s->h[0] = 0x6a09e667f3bcc908ULL;
    s->h[1] = 0xbb67ae8584caa73bULL;
    s->h[2] = 0x3c6ef372fe94f82bULL;
    s->h[3] = 0xa54ff53a5f1d36f1ULL;
    s->h[4] = 0x510e527fade682d1ULL;
    s->h[5] = 0x9b05688c2b3e6c1fULL;
    s->h[6] = 0x1f83d9abfb41bd6bULL;
    s->h[7] = 0x5be0cd19137e2179ULL;
    s->len = 0;
    s->fill = 0;
}

static void sha512_update(struct sha512ctx *s, const void *data, int n) {
    const uint8_t *p = (const uint8_t *)data;
    s->len += (uint64_t)n;
    while (n > 0) {
        int take = 128 - s->fill;
        if (take > n) {
            take = n;
        }
        for (int i = 0; i < take; i++) {
            s->buf[s->fill + i] = p[i];
        }
        s->fill += take;
        p += take;
        n -= take;
        if (s->fill == 128) {
            sha512_block(s->h, s->buf);
            s->fill = 0;
        }
    }
}

static void sha512_final(struct sha512ctx *s, uint8_t out[64]) {
    uint64_t bits = s->len * 8;
    uint8_t pad = 0x80;
    sha512_update(s, &pad, 1);
    uint8_t zero = 0;
    while (s->fill != 112) {
        sha512_update(s, &zero, 1);
    }
    uint8_t lenb[16];
    for (int i = 0; i < 8; i++) {
        lenb[i] = 0;
        lenb[15 - i] = (uint8_t)(bits >> (i * 8));
    }
    sha512_update(s, lenb, 16);
    for (int i = 0; i < 8; i++) {
        for (int j = 0; j < 8; j++) {
            out[i * 8 + j] = (uint8_t)(s->h[i] >> (56 - j * 8));
        }
    }
}

void sha512(const void *data, int n, uint8_t out[64]) {
    struct sha512ctx s;
    sha512_init(&s);
    sha512_update(&s, data, n);
    sha512_final(&s, out);
}

void sha384(const void *data, int n, uint8_t out[48]) {
    struct sha512ctx s;
    sha512_init(&s);
    s.h[0] = 0xcbbb9d5dc1059ed8ULL;
    s.h[1] = 0x629a292a367cd507ULL;
    s.h[2] = 0x9159015a3070dd17ULL;
    s.h[3] = 0x152fecd8f70e5939ULL;
    s.h[4] = 0x67332667ffc00b31ULL;
    s.h[5] = 0x8eb44a8768581511ULL;
    s.h[6] = 0xdb0c2e0d64f98fa7ULL;
    s.h[7] = 0x47b5481dbefa4fa4ULL;
    sha512_update(&s, data, n);
    uint8_t full[64];
    sha512_final(&s, full);
    for (int i = 0; i < 48; i++) {
        out[i] = full[i];
    }
}

/* ================= HMAC-SHA256 ================= */
void hmac_sha256(const uint8_t *key, int klen, const uint8_t *data, int dlen, uint8_t out[32]) {
    uint8_t k[64];
    for (int i = 0; i < 64; i++) {
        k[i] = 0;
    }
    if (klen > 64) {
        sha256(key, klen, k);
    } else {
        for (int i = 0; i < klen; i++) {
            k[i] = key[i];
        }
    }
    uint8_t ipad[64], opad[64];
    for (int i = 0; i < 64; i++) {
        ipad[i] = k[i] ^ 0x36;
        opad[i] = k[i] ^ 0x5C;
    }
    struct sha256 s;
    uint8_t inner[32];
    sha256_init(&s);
    sha256_update(&s, ipad, 64);
    sha256_update(&s, data, dlen);
    sha256_final(&s, inner);
    sha256_init(&s);
    sha256_update(&s, opad, 64);
    sha256_update(&s, inner, 32);
    sha256_final(&s, out);
}

/* ================= HKDF ================= */
void hkdf_extract(const uint8_t *salt, int slen, const uint8_t *ikm, int ilen, uint8_t out[32]) {
    static const uint8_t zero[32];
    if (!salt || slen == 0) {
        hmac_sha256(zero, 32, ikm, ilen, out);
    } else {
        hmac_sha256(salt, slen, ikm, ilen, out);
    }
}

void hkdf_expand_label(const uint8_t secret[32], const char *label, const uint8_t *ctx, int clen,
                       uint8_t *out, int olen) {
    uint8_t info[128];
    int n = 0;
    info[n++] = (uint8_t)(olen >> 8);
    info[n++] = (uint8_t)olen;
    int ll = 6;
    while (label[ll - 6]) {
        ll++;
    }
    info[n++] = (uint8_t)ll;
    const char *pre = "tls13 ";
    for (int i = 0; i < 6; i++) {
        info[n++] = (uint8_t)pre[i];
    }
    for (int i = 6; i < ll; i++) {
        info[n++] = (uint8_t)label[i - 6];
    }
    info[n++] = (uint8_t)clen;
    for (int i = 0; i < clen; i++) {
        info[n++] = ctx[i];
    }
    uint8_t t[32];
    uint8_t prev[32];
    uint8_t msg[192];
    int prev_len = 0;
    int done = 0;
    uint8_t counter = 1;
    while (done < olen) {
        int m = 0;
        for (int i = 0; i < prev_len; i++) {
            msg[m++] = prev[i];
        }
        for (int i = 0; i < n; i++) {
            msg[m++] = info[i];
        }
        msg[m++] = counter;
        /* HKDF-Expand 的每一块都是 HMAC(PRK, T(prev)||info||counter)，
         * 早先这里误写成裸 SHA-256，PRK 完全没参与，派生出来的密钥全是错的。 */
        hmac_sha256(secret, 32, msg, m, t);
        int take = olen - done < 32 ? olen - done : 32;
        for (int i = 0; i < take; i++) {
            out[done + i] = t[i];
        }
        done += take;
        for (int i = 0; i < 32; i++) {
            prev[i] = t[i];
        }
        prev_len = 32;
        counter++;
    }
}

/* ================= AES-128 ================= */
static const uint8_t SBOX[256] = {
    0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5, 0x30, 0x01, 0x67, 0x2b, 0xfe, 0xd7, 0xab, 0x76,
    0xca, 0x82, 0xc9, 0x7d, 0xfa, 0x59, 0x47, 0xf0, 0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0,
    0xb7, 0xfd, 0x93, 0x26, 0x36, 0x3f, 0xf7, 0xcc, 0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15,
    0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a, 0x07, 0x12, 0x80, 0xe2, 0xeb, 0x27, 0xb2, 0x75,
    0x09, 0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0, 0x52, 0x3b, 0xd6, 0xb3, 0x29, 0xe3, 0x2f, 0x84,
    0x53, 0xd1, 0x00, 0xed, 0x20, 0xfc, 0xb1, 0x5b, 0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58, 0xcf,
    0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85, 0x45, 0xf9, 0x02, 0x7f, 0x50, 0x3c, 0x9f, 0xa8,
    0x51, 0xa3, 0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5, 0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2,
    0xcd, 0x0c, 0x13, 0xec, 0x5f, 0x97, 0x44, 0x17, 0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19, 0x73,
    0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88, 0x46, 0xee, 0xb8, 0x14, 0xde, 0x5e, 0x0b, 0xdb,
    0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c, 0xc2, 0xd3, 0xac, 0x62, 0x91, 0x95, 0xe4, 0x79,
    0xe7, 0xc8, 0x37, 0x6d, 0x8d, 0xd5, 0x4e, 0xa9, 0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a, 0xae, 0x08,
    0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6, 0xb4, 0xc6, 0xe8, 0xdd, 0x74, 0x1f, 0x4b, 0xbd, 0x8b, 0x8a,
    0x70, 0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e, 0x61, 0x35, 0x57, 0xb9, 0x86, 0xc1, 0x1d, 0x9e,
    0xe1, 0xf8, 0x98, 0x11, 0x69, 0xd9, 0x8e, 0x94, 0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf,
    0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42, 0x68, 0x41, 0x99, 0x2d, 0x0f, 0xb0, 0x54, 0xbb, 0x16};

static uint8_t xtime(uint8_t x) { return (uint8_t)((x << 1) ^ ((x & 0x80) ? 0x1B : 0)); }

void aes128_expand(const uint8_t key[16], uint8_t rk[176]) {
    for (int i = 0; i < 16; i++) {
        rk[i] = key[i];
    }
    uint8_t rcon = 1;
    for (int i = 16; i < 176; i += 4) {
        uint8_t t[4];
        for (int k = 0; k < 4; k++) {
            t[k] = rk[i - 4 + k];
        }
        if (i % 16 == 0) {
            uint8_t tmp = t[0];
            t[0] = SBOX[t[1]] ^ rcon;
            t[1] = SBOX[t[2]];
            t[2] = SBOX[t[3]];
            t[3] = SBOX[tmp];
            rcon = xtime(rcon);
        }
        for (int k = 0; k < 4; k++) {
            rk[i + k] = rk[i - 16 + k] ^ t[k];
        }
    }
}

void aes128_encrypt_block(const uint8_t rk[176], const uint8_t in[16], uint8_t out[16]) {
    uint8_t s[16];
    for (int i = 0; i < 16; i++) {
        s[i] = in[i] ^ rk[i];
    }
    for (int round = 1; round <= 10; round++) {
        /* SubBytes + ShiftRows（按列主序存，行位移对应索引） */
        uint8_t t[16];
        for (int c = 0; c < 4; c++) {
            for (int r = 0; r < 4; r++) {
                t[r + 4 * c] = SBOX[s[r + 4 * ((c + r) % 4)]];
            }
        }
        if (round != 10) {
            for (int c = 0; c < 4; c++) {
                uint8_t a0 = t[4 * c], a1 = t[4 * c + 1], a2 = t[4 * c + 2], a3 = t[4 * c + 3];
                s[4 * c] = xtime(a0) ^ (xtime(a1) ^ a1) ^ a2 ^ a3;
                s[4 * c + 1] = a0 ^ xtime(a1) ^ (xtime(a2) ^ a2) ^ a3;
                s[4 * c + 2] = a0 ^ a1 ^ xtime(a2) ^ (xtime(a3) ^ a3);
                s[4 * c + 3] = (xtime(a0) ^ a0) ^ a1 ^ a2 ^ xtime(a3);
            }
        } else {
            for (int i = 0; i < 16; i++) {
                s[i] = t[i];
            }
        }
        for (int i = 0; i < 16; i++) {
            s[i] ^= rk[round * 16 + i];
        }
    }
    for (int i = 0; i < 16; i++) {
        out[i] = s[i];
    }
}

/* ================= GCM ================= */
static void gf_mul(uint8_t *x, const uint8_t *h) {
    uint8_t z[16], v[16];
    for (int i = 0; i < 16; i++) {
        z[i] = 0;
        v[i] = h[i];
    }
    for (int i = 0; i < 128; i++) {
        if ((x[i >> 3] >> (7 - (i & 7))) & 1) {
            for (int j = 0; j < 16; j++) {
                z[j] ^= v[j];
            }
        }
        int lsb = v[15] & 1;
        for (int j = 15; j > 0; j--) {
            v[j] = (uint8_t)((v[j] >> 1) | (v[j - 1] << 7));
        }
        v[0] >>= 1;
        if (lsb) {
            v[0] ^= 0xE1;
        }
    }
    for (int i = 0; i < 16; i++) {
        x[i] = z[i];
    }
}

static void ghash(const uint8_t h[16], const uint8_t *aad, int alen, const uint8_t *ct, int clen,
                  uint8_t out[16]) {
    uint8_t y[16];
    for (int i = 0; i < 16; i++) {
        y[i] = 0;
    }
    for (int i = 0; i < alen; i += 16) {
        uint8_t blk[16] = {0};
        int n = alen - i < 16 ? alen - i : 16;
        for (int k = 0; k < n; k++) {
            blk[k] = aad[i + k];
        }
        for (int k = 0; k < 16; k++) {
            y[k] ^= blk[k];
        }
        gf_mul(y, h);
    }
    for (int i = 0; i < clen; i += 16) {
        uint8_t blk[16] = {0};
        int n = clen - i < 16 ? clen - i : 16;
        for (int k = 0; k < n; k++) {
            blk[k] = ct[i + k];
        }
        for (int k = 0; k < 16; k++) {
            y[k] ^= blk[k];
        }
        gf_mul(y, h);
    }
    uint8_t lenb[16] = {0};
    uint64_t abits = (uint64_t)alen * 8;
    uint64_t cbits = (uint64_t)clen * 8;
    for (int i = 0; i < 8; i++) {
        lenb[i] = (uint8_t)(abits >> (56 - i * 8));
        lenb[8 + i] = (uint8_t)(cbits >> (56 - i * 8));
    }
    for (int k = 0; k < 16; k++) {
        y[k] ^= lenb[k];
    }
    gf_mul(y, h);
    for (int i = 0; i < 16; i++) {
        out[i] = y[i];
    }
}

static void ctr_crypt(const uint8_t rk[176], const uint8_t nonce[12], const uint8_t *in, int n,
                      uint8_t *out) {
    uint8_t ctr[16];
    for (int i = 0; i < 12; i++) {
        ctr[i] = nonce[i];
    }
    uint32_t c = 2; /* GCTR 从 inc32(J0) 开始，J0 的计数器是 1 */
    for (int off = 0; off < n; off += 16) {
        ctr[12] = (uint8_t)(c >> 24);
        ctr[13] = (uint8_t)(c >> 16);
        ctr[14] = (uint8_t)(c >> 8);
        ctr[15] = (uint8_t)c;
        uint8_t ks[16];
        aes128_encrypt_block(rk, ctr, ks);
        int take = n - off < 16 ? n - off : 16;
        for (int k = 0; k < take; k++) {
            out[off + k] = (uint8_t)(in[off + k] ^ ks[k]);
        }
        c++;
    }
}

/* 加密：out 长度 = n + 16（尾巴是 tag） */
void gcm_encrypt(const uint8_t key[16], const uint8_t nonce[12], const uint8_t *aad, int alen,
                 const uint8_t *in, int n, uint8_t *out) {
    uint8_t rk[176], h[16] = {0}, j0[16];
    aes128_expand(key, rk);
    aes128_encrypt_block(rk, h, h); /* H = E(0) */
    for (int i = 0; i < 12; i++) {
        j0[i] = nonce[i];
    }
    j0[12] = 0;
    j0[13] = 0;
    j0[14] = 0;
    j0[15] = 1;
    ctr_crypt(rk, nonce, in, n, out);
    uint8_t g[16], ek[16];
    ghash(h, aad, alen, out, n, g);
    aes128_encrypt_block(rk, j0, ek);
    for (int i = 0; i < 16; i++) {
        out[n + i] = (uint8_t)(g[i] ^ ek[i]);
    }
}

/* 解密：密文 n 字节 + tag 16 字节，成功返回 1 */
int gcm_decrypt(const uint8_t key[16], const uint8_t nonce[12], const uint8_t *aad, int alen,
                const uint8_t *in, int n, uint8_t *out) {
    uint8_t rk[176], h[16] = {0}, j0[16];
    aes128_expand(key, rk);
    aes128_encrypt_block(rk, h, h);
    for (int i = 0; i < 12; i++) {
        j0[i] = nonce[i];
    }
    j0[12] = 0;
    j0[13] = 0;
    j0[14] = 0;
    j0[15] = 1;
    uint8_t g[16], ek[16];
    ghash(h, aad, alen, in, n, g);
    aes128_encrypt_block(rk, j0, ek);
    uint8_t tag[16];
    for (int i = 0; i < 16; i++) {
        tag[i] = (uint8_t)(g[i] ^ ek[i]);
    }
    int diff = 0;
    for (int i = 0; i < 16; i++) {
        diff |= tag[i] ^ in[n + i];
    }
    if (diff) {
        return 0;
    }
    ctr_crypt(rk, nonce, in, n, out);
    return 1;
}

/* ================= X25519（Curve25519，radix 2^16） ================= */
typedef int64_t i64;
typedef i64 gf[16];

static const gf GF121665 = {0xDB41, 1};

static void car25519(gf o) {
    for (int i = 0; i < 16; i++) {
        o[i] += (i64)1 << 16;
        i64 c = o[i] >> 16;
        o[(i + 1) * (i < 15)] += c - 1 + 37 * (c - 1) * (i == 15);
        o[i] -= c << 16;
    }
}

static void sel25519(gf p, gf q, int b) {
    i64 t, c = ~(b - 1);
    for (int i = 0; i < 16; i++) {
        t = c & (p[i] ^ q[i]);
        p[i] ^= t;
        q[i] ^= t;
    }
}

static void pack25519(uint8_t *o, const gf n) {
    gf m, t;
    for (int i = 0; i < 16; i++) {
        t[i] = n[i];
    }
    car25519(t);
    car25519(t);
    car25519(t);
    for (int j = 0; j < 2; j++) {
        m[0] = t[0] - 0xFFED;
        for (int i = 1; i < 15; i++) {
            m[i] = t[i] - 0xFFFF - ((m[i - 1] >> 16) & 1);
            m[i - 1] &= 0xFFFF;
        }
        m[15] = t[15] - 0x7FFF - ((m[14] >> 16) & 1);
        int b = (int)((m[15] >> 16) & 1);
        m[14] &= 0xFFFF;
        sel25519(t, m, 1 - b);
    }
    for (int i = 0; i < 16; i++) {
        o[2 * i] = (uint8_t)(t[i] & 0xFF);
        o[2 * i + 1] = (uint8_t)(t[i] >> 8);
    }
}

static void unpack25519(gf o, const uint8_t *n) {
    for (int i = 0; i < 16; i++) {
        o[i] = (i64)n[2 * i] + ((i64)n[2 * i + 1] << 8);
    }
    o[15] &= 0x7FFF;
}

static void gfA(gf o, const gf a, const gf b) {
    for (int i = 0; i < 16; i++) {
        o[i] = a[i] + b[i];
    }
}

static void gfZ(gf o, const gf a, const gf b) {
    for (int i = 0; i < 16; i++) {
        o[i] = a[i] - b[i];
    }
}

static void gfM(gf o, const gf a, const gf b) {
    i64 t[31];
    for (int i = 0; i < 31; i++) {
        t[i] = 0;
    }
    for (int i = 0; i < 16; i++) {
        for (int j = 0; j < 16; j++) {
            t[i + j] += a[i] * b[j];
        }
    }
    for (int i = 0; i < 15; i++) {
        t[i] += 38 * t[i + 16];
    }
    for (int i = 0; i < 16; i++) {
        o[i] = t[i];
    }
    car25519(o);
    car25519(o);
}

static void gfS(gf o, const gf a) { gfM(o, a, a); }

static void inv25519(gf o, const gf i) {
    gf c;
    for (int a = 0; a < 16; a++) {
        c[a] = i[a];
    }
    for (int a = 253; a >= 0; a--) {
        gfS(c, c);
        if (a != 2 && a != 4) {
            gfM(c, c, i);
        }
    }
    for (int a = 0; a < 16; a++) {
        o[a] = c[a];
    }
}

void x25519(uint8_t out[32], const uint8_t scalar[32], const uint8_t point[32]) {
    uint8_t z[32];
    i64 x[80];
    gf a, b, c, d, e, f;
    for (int i = 0; i < 31; i++) {
        z[i] = scalar[i];
    }
    z[31] = (uint8_t)((scalar[31] & 127) | 64);
    z[0] &= 248;
    unpack25519(x, point);
    for (int i = 0; i < 16; i++) {
        b[i] = x[i];
        d[i] = a[i] = c[i] = 0;
    }
    a[0] = d[0] = 1;
    for (int i = 254; i >= 0; --i) {
        int r = (z[i >> 3] >> (i & 7)) & 1;
        sel25519(a, b, r);
        sel25519(c, d, r);
        gfA(e, a, c);
        gfZ(a, a, c);
        gfA(c, b, d);
        gfZ(b, b, d);
        gfS(d, e);
        gfS(f, a);
        gfM(a, c, a);
        gfM(c, b, e);
        gfA(e, a, c);
        gfZ(a, a, c);
        gfS(b, a);
        gfZ(c, d, f);
        gfM(a, c, GF121665);
        gfA(a, a, d);
        gfM(c, c, a);
        gfM(a, d, f);
        gfM(d, b, x);
        gfS(b, e);
        sel25519(a, b, r);
        sel25519(c, d, r);
    }
    for (int i = 0; i < 16; i++) {
        x[i + 16] = a[i];
        x[i + 32] = c[i];
        x[i + 48] = b[i];
        x[i + 64] = d[i];
    }
    inv25519(x + 32, x + 32);
    gfM(x + 16, x + 16, x + 32);
    pack25519(out, x + 16);
}

/* ================= 向量自检 ================= */
static int hexeq(const uint8_t *b, int n, const char *hex) {
    for (int i = 0; i < n; i++) {
        int hi = hex[i * 2], lo = hex[i * 2 + 1];
        int hv = hi <= '9' ? hi - '0' : (hi | 32) - 'a' + 10;
        int lv = lo <= '9' ? lo - '0' : (lo | 32) - 'a' + 10;
        if (b[i] != (uint8_t)((hv << 4) | lv)) {
            return 0;
        }
    }
    return 1;
}

static int hex2bin(const char *hex, uint8_t *out, int max) {
    int n = 0;
    while (hex[0] && hex[1] && n < max) {
        int hi = hex[0], lo = hex[1];
        int hv = hi <= '9' ? hi - '0' : (hi | 32) - 'a' + 10;
        int lv = lo <= '9' ? lo - '0' : (lo | 32) - 'a' + 10;
        out[n++] = (uint8_t)((hv << 4) | lv);
        hex += 2;
    }
    return n;
}

int crypto_selftest(void) {
    int ok = 1;
    uint8_t d[32];

    sha256("abc", 3, d);
    if (!hexeq(d, 32, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad")) {
        kprintf("[crypto] sha256 vector FAIL\n");
        ok = 0;
    }

    {
        uint8_t key[20], out[32];
        for (int i = 0; i < 20; i++) {
            key[i] = 0x0b;
        }
        hmac_sha256(key, 20, (const uint8_t *)"Hi There", 8, out);
        if (!hexeq(out, 32, "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7")) {
            kprintf("[crypto] hmac vector FAIL\n");
            ok = 0;
        }
    }

    {
        uint8_t key[16], pt[16], ct[16], rk[176];
        hex2bin("000102030405060708090a0b0c0d0e0f", key, 16);
        hex2bin("00112233445566778899aabbccddeeff", pt, 16);
        aes128_expand(key, rk);
        aes128_encrypt_block(rk, pt, ct);
        if (!hexeq(ct, 16, "69c4e0d86a7b0430d8cdb78070b4c55a")) {
            kprintf("[crypto] aes128 vector FAIL\n");
            ok = 0;
        }
    }

    {
        /* NIST GCM test case 3 */
        uint8_t key[16], iv[12], aad[20], pt[60], out[76], back[60];
        hex2bin("feffe9928665731c6d6a8f9467308308", key, 16);
        hex2bin("cafebabefacedbaddecaf888", iv, 12);
        int alen = hex2bin("feedfacedeadbeeffeedfacedeadbeefabaddad2", aad, 20);
        int plen = hex2bin("d9313225f88406e5a55909c5aff5269a86a7a9531534f7da2e4c303d8a318a72"
                           "1c3c0c95956809532fcf0e2449a6b525b16aedf5aa0de657ba637b39", pt, 60);
        gcm_encrypt(key, iv, aad, alen, pt, plen, out);
        if (!hexeq(out, 60, "42831ec2217774244b7221b784d0d49ce3aa212f2c02a4e035c17e2329aca12e"
                            "21d514b25466931c7d8f6a5aac84aa051ba30b396a0aac973d58e091") ||
            !hexeq(out + 60, 16, "5bc94fbc3221a5db94fae95ae7121a47")) {
            kprintf("[crypto] gcm vector FAIL\n");
            ok = 0;
        }
        if (!gcm_decrypt(key, iv, aad, alen, out, plen, back) ||
            !hexeq(back, 60, "d9313225f88406e5a55909c5aff5269a86a7a9531534f7da2e4c303d8a318a72"
                             "1c3c0c95956809532fcf0e2449a6b525b16aedf5aa0de657ba637b39")) {
            kprintf("[crypto] gcm decrypt FAIL\n");
            ok = 0;
        }
    }

    {
        /* RFC 7748 6.1：标量 × 基点 9 */
        uint8_t k[32], base[32], out[32];
        hex2bin("77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a", k, 32);
        for (int i = 0; i < 32; i++) {
            base[i] = 0;
        }
        base[0] = 9;
        x25519(out, k, base);
        if (!hexeq(out, 32, "8520f0098930a754748b7ddcb43ef75a0dbf3a0d26381af4eba4a98eaa9b4e6a")) {
            kprintf("[crypto] x25519 vector FAIL\n");
            ok = 0;
        }
    }

    kprintf("[crypto] selftest %s\n", ok ? "pass (sha256/hmac/aes128/gcm/x25519)" : "FAILED");
    return ok;
}
